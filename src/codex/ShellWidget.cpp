// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/ShellWidget.h"

#include "codex/AttachmentDraft.h"
#include "codex/ConnectionDialog.h"
#include "codex/FileSelectionDialog.h"
#include "codex/ForkNaming.h"
#include "codex/FrontendSession.h"
#include "codex/NewThreadDialog.h"
#include "codex/NodeGraphJson.h"
#include "codex/ObservationDialog.h"
#include "codex/PendingRequestDialog.h"
#include "codex/PendingRequestPolicy.h"
#include "codex/TurnSettingsPolicy.h"
#include "codex/UiStatus.h"
#include "codex/middle/ComposerPane.h"
#include "codex/middle/ConversationView.h"
#include "codex/middle/InspectorPane.h"
#include "codex/middle/MiddleRegionWidget.h"
#include "codex/middle/MiddleTypes.h"
#include "codex/middle/ThreadPane.h"
#include "codex/nodegraph/Messages.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ProtocolUpdater.h"
#include "codex/nodegraph/ThreadChannels.h"
#include "codex/nodegraph/Value.h"
#include "codex/nodegraph/WorkerLogic.h"
#include "codex/ui/BrandMark.h"
#include "codex/ui/ExpandingPromptEditor.h"
#include "codex/ui/NodeGraphUiAdapter.h"
#include "codex/ui/UiStyle.h"
#include "codex/ui/UiViewState.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDialog>
#include <QElapsedTimer>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QSizePolicy>
#include <QStyle>
#include <QTabWidget>
#include <QThreadPool>
#include <QTimer>
#include <QToolButton>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <qbytearray.h>
#include <qchar.h>
#include <qcontainerfwd.h>
#include <qfontmetrics.h>
#include <qlist.h>
#include <qmetatype.h>
#include <qminmax.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qpoint.h>
#include <qstring.h>
#include <qswap.h>
#include <qtypes.h>
#include <qvariant.h>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace codexui::codex {
    namespace {

        using nodegraph::boolFromValue;
        using nodegraph::exactStringFromValue;
        using nodegraph::signedIntegerFromValue;
        using nodegraph::valueMember;

        constexpr auto DraftThreadId = "draft:new-thread";
        constexpr int GraphRetryDelayMilliseconds = 8;
        constexpr qint64 PaneCommitBudgetMilliseconds = 8;
        constexpr std::size_t ConversationPresentationRowsPerPass = 8;
        constexpr int ConversationProjectionQuietMilliseconds = 500;

        bool containsKind(const nodegraph::GraphChanged& change, std::initializer_list<nodegraph::NodeKind> kinds) {
            const auto matches = [kinds](const nodegraph::NodeRef& node) {
                return node && std::ranges::find(kinds, node->id().kind) != kinds.end();
            };
            return std::ranges::any_of(change.affected, matches) || std::ranges::any_of(change.removed, matches);
        }

        QString text(std::string_view value) {
            return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
        }

        std::string utf8(const QString& value) {
            return value.toUtf8().toStdString();
        }

        QString lastActivityText(std::int64_t timestamp) {
            const QDateTime activity = QDateTime::fromSecsSinceEpoch(timestamp).toLocalTime();
            const QDateTime now = QDateTime::currentDateTime();
            const QString formatted = activity.date() == now.date() ? activity.toString(QStringLiteral("HH:mm:ss"))
                                                                    : activity.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            return QStringLiteral("Last activity: %1").arg(formatted);
        }

        void collectThreadTitles(const std::vector<ui::ThreadListRow>& rows, std::vector<std::string>& titles) {
            for (const ui::ThreadListRow& row : rows) {
                titles.push_back(row.title);
                collectThreadTitles(row.children, titles);
            }
        }

        bool fieldChanged(const nodegraph::NodeGraph::ReadAccess& read,
                          const nodegraph::NodeRef& node,
                          std::string_view field,
                          std::uint64_t revision) {
            return node && read.contains(node) && read.fieldChangedRevision(node, field) == revision;
        }

        struct ThreadPaneRoute {
            bool affected = false;
            bool structural = false;
            std::vector<nodegraph::NodeRef> rows;
            std::uint64_t graphRevision = 0;
        };

        enum class ThreadSelectionOrigin { Graph, User };

        ThreadPaneRoute threadPaneRoute(const nodegraph::GraphChanged& change,
                                        const nodegraph::NodeGraph::ReadAccess& access,
                                        middle::ThreadPane::SortCriterion sortCriterion,
                                        ui::ThreadGrouping grouping,
                                        std::uint64_t lastRoutedRevision) {
            if (lastRoutedRevision != 0 && change.revision != 0 && change.revision <= lastRoutedRevision)
                return {};
            if (change.rescanRequired)
                return {true, true, {}, access.revision()};
            if (containsKind(change, {nodegraph::NodeKind::Project, nodegraph::NodeKind::ThreadSection}) ||
                std::ranges::any_of(change.affected, [](const auto& node) {
                    return node && node->id().kind == nodegraph::NodeKind::Catalog && node->id().canonical.starts_with("thread-browser:");
                }))
                return {true, true, {}, access.revision()};
            if (containsKind(change, {nodegraph::NodeKind::Connection, nodegraph::NodeKind::Interaction}) ||
                std::ranges::any_of(change.removed, [](const auto& node) {
                    return node && (node->id().kind == nodegraph::NodeKind::Runtime || node->id().kind == nodegraph::NodeKind::Connection ||
                                    node->id().kind == nodegraph::NodeKind::Thread);
                }))
                return {true, true, {}};
            const auto* read = &access;
            constexpr std::array<std::string_view, 23> Fields{"projectId",
                                                              "section",
                                                              "sectionEnteredAt",
                                                              "name",
                                                              "localNameOverlay",
                                                              "title",
                                                              "preview",
                                                              "cwd",
                                                              "workspace",
                                                              "status",
                                                              "createdAt",
                                                              "updatedAt",
                                                              "recencyAt",
                                                              "lastActivityAt",
                                                              "localActivityAt",
                                                              "localPromptActivityAt",
                                                              "confirmedLocalPromptActivityAt",
                                                              "hydrationState",
                                                              "subscriptionPhase",
                                                              "path",
                                                              "ephemeral",
                                                              "uninspectedResult",
                                                              "archived"};
            ThreadPaneRoute route;
            route.graphRevision = change.revision;
            for (const nodegraph::NodeRef& node : change.affected) {
                if (!node || !read->contains(node))
                    continue;
                if (node->id().kind == nodegraph::NodeKind::Runtime) {
                    if (read->structureChangedRevision(node) == change.revision)
                        return {true, true, {}};
                    continue;
                }
                if (node->id().kind == nodegraph::NodeKind::Item) {
                    const auto state = read->state(node);
                    if (!state || exactStringFromValue(valueMember(*state, "type")) != "localPrompt")
                        continue;
                    nodegraph::NodeRef owner = read->parent(node);
                    while (owner && owner->id().kind != nodegraph::NodeKind::Thread)
                        owner = read->parent(owner);
                    if (owner && std::ranges::find(route.rows, owner) == route.rows.end()) {
                        route.affected = true;
                        route.rows.push_back(std::move(owner));
                    }
                    continue;
                }
                if (node->id().kind == nodegraph::NodeKind::Turn && read->statusChangedRevision(node) == change.revision) {
                    const auto owner = read->parent(node);
                    if (owner && exactStringFromValue(valueMember(*read->state(owner), "uninspectedResult")) == node->id().canonical) {
                        route.affected = true;
                        route.structural = true;
                    }
                }
                if (node->id().kind != nodegraph::NodeKind::Thread)
                    continue;
                const bool presentationChanged =
                    read->statusChangedRevision(node) == change.revision || std::ranges::any_of(Fields, [&](std::string_view field) {
                        return fieldChanged(*read, node, field, change.revision);
                    });
                if (!presentationChanged && read->structureChangedRevision(node) != change.revision)
                    continue;
                const bool sortChanged =
                    (sortCriterion == middle::ThreadPane::SortCriterion::Alphanumeric &&
                     (fieldChanged(*read, node, "name", change.revision) ||
                      fieldChanged(*read, node, "localNameOverlay", change.revision) ||
                      fieldChanged(*read, node, "title", change.revision) || fieldChanged(*read, node, "preview", change.revision))) ||
                    (sortCriterion == middle::ThreadPane::SortCriterion::Created &&
                     fieldChanged(*read, node, "createdAt", change.revision)) ||
                    (sortCriterion == middle::ThreadPane::SortCriterion::Recency &&
                     (fieldChanged(*read, node, "recencyAt", change.revision) ||
                      fieldChanged(*read, node, "localPromptActivityAt", change.revision) ||
                      fieldChanged(*read, node, "confirmedLocalPromptActivityAt", change.revision)));
                if (read->structureChangedRevision(node) == change.revision ||
                    (grouping != ui::ThreadGrouping::Ungrouped && read->statusChangedRevision(node) == change.revision) || sortChanged ||
                    fieldChanged(*read, node, "uninspectedResult", change.revision) ||
                    fieldChanged(*read, node, "archived", change.revision)) {
                    return {true, true, {}};
                }
                route.affected = true;
                if (std::ranges::find(route.rows, node) == route.rows.end())
                    route.rows.push_back(node);
            }
            // Family activity requires a complete presentation refresh, not action rejection.
            route.structural =
                route.structural || std::ranges::any_of(route.rows, [&](const auto& node) {
                    return std::ranges::any_of(std::array{nodegraph::RelationKind::StructuralChildThread,
                                                          nodegraph::RelationKind::AgentChildThread,
                                                          nodegraph::RelationKind::ForkChildThread},
                                               [&](auto kind) {
                                                   return read->relatedCount(node, kind) != 0 || read->hasIncomingRelation(node, kind);
                                               });
                });
            return route;
        }

        std::vector<AttachmentDraft> graphAttachmentDrafts(const nodegraph::NodeState& state) {
            std::vector<AttachmentDraft> result;
            const nodegraph::Value* attachments = valueMember(state, "attachments");
            const nodegraph::Value::Array* array = attachments ? attachments->asArray() : nullptr;
            if (!array)
                return result;
            result.reserve(array->size());
            for (const nodegraph::Value& entry : *array) {
                const nodegraph::Value::Object* object = entry.asObject();
                if (!object)
                    continue;
                AttachmentDraft attachment;
                attachment.path = exactStringFromValue(valueMember(*object, "path"));
                attachment.name = exactStringFromValue(valueMember(*object, "displayName"));
                attachment.mimeType = exactStringFromValue(valueMember(*object, "mimeType"));
                if (!attachment.path.empty())
                    result.emplace_back(std::move(attachment));
            }
            return result;
        }

        bool shellChromeAffected(const nodegraph::GraphChanged& change,
                                 const nodegraph::NodeGraph::ReadAccess& access,
                                 const nodegraph::NodeRef& selectedThread) {
            if (change.rescanRequired)
                return true;
            constexpr std::size_t MaximumFilteredNodes = 64;
            if (change.affected.size() + change.removed.size() > MaximumFilteredNodes)
                return true;

            const auto* read = &access;
            const auto directlyAffectsChrome = [&](const auto& node) {
                if (!node)
                    return false;
                if (!read->contains(node))
                    return true;
                switch (node->id().kind) {
                    case nodegraph::NodeKind::Configuration:
                    case nodegraph::NodeKind::Connection:
                        return true;
                    case nodegraph::NodeKind::Account:
                        return node->id().canonical == "account/usage/read";
                    case nodegraph::NodeKind::Catalog:
                        return node->id().canonical == "model" || node->id().canonical == "permissionProfile";
                    case nodegraph::NodeKind::Thread: {
                        if (fieldChanged(*read, node, "tokenUsage", change.revision) ||
                            read->structureChangedRevision(node) == change.revision)
                            return true;
                        if (!selectedThread || node != selectedThread)
                            return false;
                        constexpr std::array<std::string_view, 16> Fields{"name",
                                                                          "title",
                                                                          "cwd",
                                                                          "workspace",
                                                                          "status",
                                                                          "hydrationState",
                                                                          "subscriptionPhase",
                                                                          "recoveryOnly",
                                                                          "lastActivityAt",
                                                                          "recencyAt",
                                                                          "updatedAt",
                                                                          "localActivityAt",
                                                                          "localPromptActivityAt",
                                                                          "settingsRevision",
                                                                          "settings",
                                                                          "settingsAcknowledgements"};
                        return read->statusChangedRevision(node) == change.revision ||
                               read->structureChangedRevision(node) == change.revision ||
                               std::ranges::any_of(Fields, [&](std::string_view field) {
                                   return fieldChanged(*read, node, field, change.revision);
                               });
                    }
                    default:
                        return false;
                }
            };
            if (std::ranges::any_of(change.affected, directlyAffectsChrome) || std::ranges::any_of(change.removed, directlyAffectsChrome))
                return true;
            if (!selectedThread)
                return false;

            const auto turnBelongsToSelection = [&](const auto& node) {
                if (!node || node->id().kind != nodegraph::NodeKind::Turn)
                    return false;
                if (read->statusChangedRevision(node) != change.revision && read->structureChangedRevision(node) != change.revision)
                    return false;
                if (read->parent(node) == selectedThread)
                    return true;
                return exactStringFromValue(valueMember(*read->state(node), "protocolThreadId")) == selectedThread->id().canonical;
            };
            return std::ranges::any_of(change.affected, turnBelongsToSelection) ||
                   std::ranges::any_of(change.removed, turnBelongsToSelection);
        }

        bool graphUiFallbackAffected(const nodegraph::GraphChanged& change, const nodegraph::NodeGraph::ReadAccess& access) {
            if (change.rescanRequired || containsKind(change, {nodegraph::NodeKind::Notice}))
                return true;
            const auto* read = &access;
            return std::ranges::any_of(change.affected, [&](const auto& node) {
                return node && read->contains(node) && node->id().kind == nodegraph::NodeKind::Runtime &&
                       (read->structureChangedRevision(node) == change.revision ||
                        fieldChanged(*read, node, "uiSelectionSerial", change.revision));
            });
        }

        bool connectionSettingsContainSelection(const nlohmann::json& settings, const nlohmann::json& selection) {
            if (!settings.is_object() || !selection.is_object())
                return false;
            const std::string transport = selection.value("transport", std::string{});
            if (transport.empty() || settings.value("selected", std::string{}) != transport)
                return false;
            const nlohmann::json available = settings.value("available", nlohmann::json::array());
            for (const auto& entry : available) {
                if (!entry.is_object() || entry.value("key", std::string{}) != transport)
                    continue;
                for (auto field = selection.cbegin(); field != selection.cend(); ++field) {
                    if (field.key() != "transport" && (!entry.contains(field.key()) || entry[field.key()] != field.value()))
                        return false;
                }
                return true;
            }
            return false;
        }

        void applyConnectionSelection(nlohmann::json& settings, const nlohmann::json& selection) {
            if (!settings.is_object() || !selection.is_object())
                return;
            const std::string transport = selection.value("transport", std::string{});
            if (transport.empty())
                return;
            settings["selected"] = transport;
            auto available = settings.find("available");
            if (available == settings.end() || !available->is_array())
                return;
            for (auto& entry : *available) {
                if (!entry.is_object() || entry.value("key", std::string{}) != transport)
                    continue;
                for (auto field = selection.cbegin(); field != selection.cend(); ++field)
                    if (field.key() != "transport")
                        entry[field.key()] = field.value();
                return;
            }
        }

        struct ShellChromeValues final {
            bool connected = false;
            bool retrying = false;
            bool canControl = false;
            bool activeTurn = false;
            bool threadAdmissionReady = true;
            bool conversationReadyForDisplay = true;
            bool hydrationFailed = false;
            bool recoveryOnly = false;
            std::string role;
            std::string providerState;
            nlohmann::json observations = nlohmann::json::object();
            std::uint64_t controllerRevision = 0;
            std::uint64_t providerRevision = 0;
            std::string selectedTransport;
            std::string workspace;
            std::string workspaceChangeUnavailable;
            std::string title;
            std::pair<std::uint64_t, std::string> threadPresentation;
            ui::TokenUsageSnapshot tokenUsage;
            UiStatus status;
            std::optional<std::int64_t> lastActivityAt;
            std::size_t totalPending = 0;
            std::optional<PendingRequestDescriptor> attention;

            bool operator==(const ShellChromeValues&) const = default;
        };

        struct LocalPendingRequest final {
            PendingRequestSubmission submission;
            std::optional<std::uint64_t> awaitingResponseAfter;
        };

        using UiStyle::makeLabel;

        QLabel* makeStatusLabel(QString value, QString objectName, int maximumWidth, const char* kind = "meta") {
            auto* label = makeLabel({}, kind);
            label->setObjectName(std::move(objectName));
            label->setWordWrap(false);
            label->setMaximumWidth(maximumWidth);
            label->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
            label->setToolTip(value);
            label->setText(label->fontMetrics().elidedText(value, Qt::ElideMiddle, label->maximumWidth()));
            return label;
        }

        void setStatusLabelText(QLabel* label, QString value) {
            const QString displayed = label->fontMetrics().elidedText(value, Qt::ElideMiddle, label->maximumWidth());
            if (label->toolTip() != value)
                label->setToolTip(value);
            if (label->text() != displayed)
                label->setText(displayed);
        }

        void setStatusTone(QFrame* dot, const QString& tone, QLabel* label = nullptr) {
            for (QWidget* target : {static_cast<QWidget*>(dot), static_cast<QWidget*>(label)}) {
                if (!target || target->property("tone").toString() == tone)
                    continue;
                target->setProperty("tone", tone);
                target->style()->unpolish(target);
                target->style()->polish(target);
                target->update();
            }
        }

    } // namespace

    struct ShellWidget::Impl final {
        Impl(ShellWidget* owner, FrontendSession& session)
            : owner(owner)
            , session(session)
            , uiAdapter(session.nodeGraph())
            , alive(std::make_shared<std::atomic_bool>(true)) {
            owner->setProperty("conversationPresentationRowsPerPassBudget", static_cast<qulonglong>(ConversationPresentationRowsPerPass));
            buildUi();
            connectUi();
            const auto token = alive;
            session.setGraphChangedHandler([this, token](const nodegraph::GraphChanged& change) {
                if (token->load(std::memory_order_acquire))
                    return handleGraphChanged(change);
                return true;
            });
            session.setProtocolDiagnosticHandler([this, token](const nodegraph::ProtocolDiagnostic& diagnostic) {
                if (token->load(std::memory_order_acquire))
                    handleProtocolDiagnostic(diagnostic);
            });
            bindGraphPanes({});
            observedProviderAuthorityRevision = middleRegion->composer().turnSettings().context().providerAuthorityRevision;
        }

        ~Impl() {
            alive->store(false, std::memory_order_release);
            projectionPool.waitForDone();
            session.setGraphChangedHandler({});
            session.setProtocolDiagnosticHandler({});
            if (!pendingUiDetachments.empty()) {
                std::vector<nodegraph::NodeRef> detached;
                detached.reserve(pendingUiDetachments.size());
                for (auto& [node, reference] : pendingUiDetachments) {
                    static_cast<void>(node);
                    detached.push_back(std::move(reference));
                }
                session.acknowledgeUiDetached(detached);
            }
            if (qApp)
                qApp->removeEventFilter(owner);
        }

        void buildUi();
        void connectUi();
        void acknowledgeConversationInput(QObject* watched);
        void scheduleGraphBinding(bool immediate = true);
        void runGraphBinding();
        void bindGraphPanes(nodegraph::NodeRef selectedThread);
        [[nodiscard]] bool refreshConversation();
        void requestConversationSnapshot();
        void requestConversationRescan();
        void requestConversationProjection(bool fullSnapshot);
        void startConversationSnapshot();
        [[nodiscard]] bool refreshInspector();
        void requestInspectorProjection(nodegraph::NodeRef thread, ui::InspectorProjection projection, ui::InspectorRowRequest request);
        void startInspectorProjection();
        void queueConversationRoute(const ui::NodeGraphUiAdapter::ConversationRoute& route);
        void clearPendingConversationItems();
        void popPendingConversationItem();
        [[nodiscard]] bool uiRetainsTarget(const nodegraph::NodeRef& target) const noexcept;
        void acknowledgeDetachedTargets();
        void schedulePaneCommit(bool immediate = false);
        void commitPendingPanes();
        [[nodiscard]] bool handleGraphChanged(const nodegraph::GraphChanged& change);
        void handleProtocolDiagnostic(const nodegraph::ProtocolDiagnostic& diagnostic);
        void reconcileGraphUiFallback();
        void selectGraphThread(nodegraph::NodeRef thread, ThreadSelectionOrigin origin, std::uint64_t graphSerial = 0);
        void render(const ui::PendingRequestsSummary* requests = nullptr);
        void renderStatus(const ShellChromeValues& values);
        void showNotice(QString message, bool error = true);
        [[nodiscard]] bool sendNodeAction(nodegraph::NodeAction action, QString rejection);
        [[nodiscard]] bool sendRuntimeAction(nodegraph::RuntimeAction action, QString rejection);
        [[nodiscard]] nodegraph::NodeRef activeTurn() const;
        [[nodiscard]] std::optional<ui::PendingRequestsSummary> pendingRequestSummary(bool* busy = nullptr);
        [[nodiscard]] std::optional<ui::InspectorPageSnapshot> pendingRequestPage(const ui::InspectorRowRequest& request,
                                                                                  bool* busy = nullptr);
        [[nodiscard]] std::optional<PendingRequestDescriptor> pendingRequest(const nodegraph::NodeRef& target);
        void applyLocalPending(PendingRequestDescriptor& request);
        [[nodiscard]] bool submitPending(const PendingRequestDescriptor& request, PendingRequestSubmission submission);
        void hydrateSelectedThreadIfNeeded(nodegraph::NodeRef thread);
        [[nodiscard]] std::optional<ui::ThreadListSnapshot> threadSnapshot(std::uint64_t* revision = nullptr);
        [[nodiscard]] QStringList projectWorkspaceRoots(const std::string& project);
        void beginThreadDraft(NewThreadDraft draft);
        void readThreadDefaults();
        void beginNewThreadDialog(std::string project = {}, std::string section = {});
        [[nodiscard]] std::optional<NewThreadDraft> suggestedForkDraft(const nodegraph::NodeRef& thread) const;
        void forkThread(const nodegraph::NodeRef& thread, NewThreadDraft draft, bool includeOptions, const nodegraph::NodeRef& turn = {});
        void beginForkThreadDialog(nodegraph::NodeRef thread, nodegraph::NodeRef turn = {});
        void renameThreadDialog(const nodegraph::NodeRef& thread);
        void changeWorkspaceDialog(const nodegraph::NodeRef& thread);
        void resumeThreadDialog(const nodegraph::NodeRef& thread, bool changeInstructions);
        void confirmDeleteThread(const nodegraph::NodeRef& thread);
        void showTurnMenu(nodegraph::NodeRef item, QPoint position);
        [[nodiscard]] bool submitPrompt(QString prompt, std::vector<AttachmentDraft> attachments);
        void recoverPrompt(const nodegraph::NodeRef& prompt);
        void presentPending(PendingRequestDescriptor request);
        void reviewPending(const nodegraph::NodeRef& target);
        void acceptPending(const nodegraph::NodeRef& target);
        void rejectPending(const nodegraph::NodeRef& target);
        void respondToRenderedPending(void (Impl::*respond)(const nodegraph::NodeRef&));

        ShellWidget* owner = nullptr;
        FrontendSession& session;
        ui::NodeGraphUiAdapter uiAdapter;
        std::shared_ptr<std::atomic_bool> alive;
        QThreadPool projectionPool;
        std::optional<NewThreadDraft> newThreadDraft;
        std::string creationDraftCorrelation;
        std::uint64_t nextCreationDraftSerial = 1;
        std::uint64_t observedProviderAuthorityRevision = 0;
        std::uint64_t routedThreadRevision = 0;
        // A rescan starts from committed presentation, even when newer graph revisions have been routed.
        std::uint64_t routedConversationRevision = 0;
        std::uint64_t appliedConversationRevision = 0;
        std::string selectedGraphThreadId;
        nodegraph::NodeRef boundGraphThread;
        std::map<const nodegraph::Node*, std::pair<nodegraph::NodeRef, QString>> retainedRenames;
        std::map<nodegraph::NodeRef, LocalPendingRequest, std::owner_less<nodegraph::NodeRef>> localPendingRequests;
        nodegraph::NodeRef reviewedRequest;
        QPointer<QPushButton> reviewSubmit;
        std::optional<nlohmann::json> retainedConnectionSelection;
        bool graphPanesBound = false;
        bool graphBindingScheduled = false;
        bool paneCommitScheduled = false;
        bool pendingThreadPane = false;
        std::deque<nodegraph::NodeRef> pendingThreadRows;
        bool pendingConversation = false;
        bool pendingConversationAuthorityReplacement = false;
        bool conversationProjectionInFlight = false;
        bool conversationProjectionRequested = false;
        bool conversationFullProjectionRequested = false;
        std::uint64_t conversationProjectionScheduleGeneration = 0;
        std::optional<middle::ConversationDelta> pendingStructuralConversationDelta;
        std::deque<nodegraph::NodeRef> pendingConversationItems;
        std::unordered_set<const nodegraph::Node*> pendingConversationItemKeys;
        std::unordered_map<const nodegraph::Node*, nodegraph::NodeRef> pendingUiDetachments;
        bool pendingInspector = false;
        bool inspectorProjectionInFlight = false;
        bool inspectorProjectionRequested = false;
        std::uint64_t inspectorProjectionGeneration = 0;
        nodegraph::NodeRef requestedInspectorThread;
        ui::InspectorProjection requestedInspectorProjection = ui::InspectorProjection::Plan;
        ui::InspectorRowRequest requestedInspectorRows;
        bool pendingChrome = false;
        bool graphFallbackScheduled = false;
        std::uint64_t lastNoticeSerial = 0;
        std::uint64_t lastSelectionSerial = 0;
        std::optional<ShellChromeValues> renderedChrome;
        std::uint64_t shellRenderCommits = 0;
        std::uint64_t threadPaneRoutes = 0;
        std::uint64_t conversationRoutes = 0;
        std::uint64_t inspectorRoutes = 0;

        middle::MiddleRegionWidget* middleRegion = nullptr;
        QPushButton* restoreSidebarButton = nullptr;
        QPushButton* restoreInspectorButton = nullptr;
        QPushButton* requestButton = nullptr;
        QToolButton* connectionButton = nullptr;
        QAction* connectAction = nullptr;
        QAction* disconnectAction = nullptr;
        QAction* reconnectAction = nullptr;
        QPushButton* controllerButton = nullptr;
        QPointer<ObservationDialog> observationDialog;
        QFrame* globalStatusDot = nullptr;
        QLabel* globalStatusLabel = nullptr;
        UiStyle::TokenUsageLabel* overallTokens = nullptr;
    };

    void ShellWidget::Impl::buildUi() {
        owner->setObjectName(QStringLiteral("applicationShell"));
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        auto* top = new QFrame;
        top->setObjectName(QStringLiteral("topBar"));
        top->setMinimumHeight(64);
        auto* topLayout = new QHBoxLayout(top);
        topLayout->setContentsMargins(18, 0, 18, 0);
        topLayout->setSpacing(12);
        topLayout->addWidget(codexui::BrandMark::createLockup());

        restoreSidebarButton = new QPushButton(QStringLiteral("Show threads"));
        restoreSidebarButton->setProperty("kind", "subtle");
        restoreSidebarButton->setMinimumHeight(32);
        restoreSidebarButton->hide();
        topLayout->addSpacing(12);
        topLayout->addWidget(restoreSidebarButton);
        topLayout->addStretch();

        restoreInspectorButton = new QPushButton(QStringLiteral("Show inspector"));
        restoreInspectorButton->setProperty("kind", "subtle");
        restoreInspectorButton->setMinimumHeight(32);
        restoreInspectorButton->hide();
        requestButton = new QPushButton;
        requestButton->setProperty("kind", "request");
        requestButton->setMinimumHeight(32);
        requestButton->hide();
        controllerButton = new QPushButton(QStringLiteral("Claim control"));
        controllerButton->setMinimumHeight(32);
        topLayout->addWidget(restoreInspectorButton);
        topLayout->addWidget(requestButton);
        topLayout->addWidget(controllerButton);

        connectionButton = new UiStyle::ChevronToolButton;
        connectionButton->setObjectName(QStringLiteral("transportButton"));
        connectionButton->setText(QStringLiteral("Connection"));
        connectionButton->setProperty("kind", "subtle");
        connectionButton->setProperty("codexChevron", true);
        connectionButton->setPopupMode(QToolButton::InstantPopup);
        connectionButton->setMinimumHeight(32);
        auto* connectionMenu = new QMenu(connectionButton);
        connectionMenu->addAction(QStringLiteral("Configure..."), owner, [this] {
            nlohmann::json settings = nlohmann::json::object();
            {
                auto read = session.nodeGraph().tryRead();
                if (!read) {
                    showNotice(QStringLiteral("Connection state is busy; try again."));
                    return;
                }
                const nodegraph::NodeRef connection = read->find({nodegraph::NodeKind::Connection, "connection"});
                if (connection) {
                    const auto state = read->state(connection);
                    if (const nodegraph::Value* value = valueMember(*state, "settings"))
                        settings = jsonFromValue(*value);
                }
            }
            if (!settings.is_object() || settings.empty()) {
                showNotice(QStringLiteral("Connection settings are not available yet."));
                return;
            }
            if (retainedConnectionSelection && connectionSettingsContainSelection(settings, *retainedConnectionSelection))
                retainedConnectionSelection.reset();
            if (retainedConnectionSelection)
                applyConnectionSelection(settings, *retainedConnectionSelection);
            ConnectionDialog dialog(std::move(settings), owner);
            if (dialog.exec() != QDialog::Accepted)
                return;
            retainedConnectionSelection = dialog.selection();
            nodegraph::RuntimeAction action;
            action.kind = nodegraph::RuntimeActionKind::ConfigureConnection;
            action.payload = objectFromJson(*retainedConnectionSelection);
            static_cast<void>(sendRuntimeAction(std::move(action), QStringLiteral("Connection settings were not sent; try again.")));
        });
        auto* observations = connectionMenu->addAction(QStringLiteral("External observations…"), owner, [this] {
            if (observationDialog) {
                observationDialog->raise();
                observationDialog->activateWindow();
            } else if (renderedChrome) {
                auto settings = renderedChrome->observations;
                if (settings.value("state", "disabled") == "disabled" && boundGraphThread) {
                    settings["conversation"] = boundGraphThread->id().canonical;
                }
                observationDialog = new ObservationDialog(settings, [this](nlohmann::json params) {
                    if (renderedChrome) {
                        params["controller"] = renderedChrome->controllerRevision;
                        params["provider"] = renderedChrome->providerRevision;
                        nodegraph::RuntimeAction action;
                        action.kind = nodegraph::RuntimeActionKind::Observations;
                        action.payload = objectFromJson(params);
                        static_cast<void>(sendRuntimeAction(std::move(action), QStringLiteral("Observation request was not admitted.")));
                    }
                }, owner);
                observationDialog->present(renderedChrome->observations, renderedChrome->canControl, {});
                observationDialog->show();
                render();
            }
        });
        observations->setObjectName("externalObservations");
        connectionMenu->addSeparator();
        connectAction = connectionMenu->addAction(QStringLiteral("Connect"), owner, [this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::Connect, {}, {}, {}, {}},
                                                QStringLiteral("Connect request was not admitted; try again.")));
        });
        disconnectAction = connectionMenu->addAction(QStringLiteral("Disconnect"), owner, [this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::Disconnect, {}, {}, {}, {}},
                                                QStringLiteral("Disconnect request was not admitted; try again.")));
        });
        reconnectAction = connectionMenu->addAction(QStringLiteral("Reconnect"), owner, [this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::Reconnect, {}, {}, {}, {}},
                                                QStringLiteral("Reconnect request was not admitted; try again.")));
        });
        connectionButton->setMenu(connectionMenu);
        topLayout->addWidget(connectionButton);
        root->addWidget(top);

        middleRegion = new middle::MiddleRegionWidget;
        root->addWidget(middleRegion, 1);

        auto* statusBar = new QFrame;
        statusBar->setObjectName(QStringLiteral("customStatusBar"));
        statusBar->setMinimumHeight(40);
        auto* statusLayout = new QHBoxLayout(statusBar);
        statusLayout->setContentsMargins(18, 0, 24, 0);
        auto* attribution = new QLabel(QStringLiteral("<span style=\"color:%1;font-weight:600\">"
                                                      "© <a style=\"color:%1;text-decoration:none;font-weight:600\" "
                                                      "href=\"https://github.com/volkerchristian\">Volker Christian</a>"
                                                      " &amp; <a style=\"color:%1;text-decoration:none;font-weight:600\" "
                                                      "href=\"https://github.com/openai/codex\">Codex</a></span>  |  "
                                                      "<a style=\"color:%1;text-decoration:none;font-weight:600\" "
                                                      "href=\"https://github.com/SNodeC/CodexUI\">CodexUI</a>  •  "
                                                      "<a style=\"color:%1;text-decoration:none;font-weight:600\" "
                                                      "href=\"https://github.com/SNodeC/AISuite\">AISuite</a>  •  "
                                                      "<span style=\"color:%2;font-size:8pt\">Powered by</span> "
                                                      "<a style=\"color:%1;text-decoration:none;font-weight:600\" "
                                                      "href=\"https://github.com/SNodeC/snode.c\">SNode.C</a>")
                                           .arg(QString::fromLatin1(UiStyle::strongText), QString::fromLatin1(UiStyle::placeholder)));
        attribution->setObjectName(QStringLiteral("statusAttribution"));
        attribution->setProperty("kind", "meta");
        attribution->setTextFormat(Qt::RichText);
        attribution->setOpenExternalLinks(true);
        attribution->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
        attribution->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        statusLayout->addWidget(attribution);
        statusLayout->addStretch();
        overallTokens = new UiStyle::TokenUsageLabel;
        overallTokens->setObjectName(QStringLiteral("overallTokenUsage"));
        statusLayout->addWidget(overallTokens);
        overallTokens->ensurePolished();
        statusLayout->setSpacing(overallTokens->fontMetrics().horizontalAdvance(QLatin1Char(' ')));
        auto* statusCaption = makeLabel(QStringLiteral("| Status"), "meta");
        statusCaption->setObjectName(QStringLiteral("globalStatusCaption"));
        statusCaption->setWordWrap(false);
        statusCaption->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
        statusLayout->addWidget(statusCaption);
        globalStatusDot = new QFrame;
        globalStatusDot->setFixedSize(10, 10);
        globalStatusDot->setProperty("kind", "statusDot");
        globalStatusDot->setObjectName(QStringLiteral("shellGlobalStatusDot"));
        statusLayout->addWidget(globalStatusDot);
        globalStatusLabel = makeStatusLabel(QStringLiteral("Offline"), QStringLiteral("globalStatusLabel"), 160, "settingLabel");
        statusLayout->addWidget(globalStatusLabel);
        root->addWidget(statusBar);
    }

    void ShellWidget::Impl::acknowledgeConversationInput(QObject* watched) {
        auto* target = qobject_cast<QWidget*>(watched);
        auto& view = middleRegion->conversation();
        auto& composer = middleRegion->composer();
        nodegraph::NodeRef completedTurn, answer;
        if (boundGraphThread && target &&
            (target == &view || view.isAncestorOf(target) || target == &composer || composer.isAncestorOf(target))) {
            auto read = session.nodeGraph().tryRead();
            if (read && read->live(boundGraphThread) && view.presentedThreadId() == boundGraphThread->id().canonical) {
                completedTurn = read->find(
                    {nodegraph::NodeKind::Turn, exactStringFromValue(valueMember(*read->state(boundGraphThread), "uninspectedResult"))});
                if (completedTurn && read->parent(completedTurn) == boundGraphThread) {
                    for (std::size_t index = read->childCount(completedTurn); index > 0 && !answer; --index) {
                        const auto item = read->childAt(completedTurn, index - 1);
                        const auto state = read->state(item);
                        if (exactStringFromValue(valueMember(*state, "type")) != "localPrompt" &&
                            (read->state(completedTurn)->status == nodegraph::NodeStatus::Failed ||
                             (exactStringFromValue(valueMember(*state, "type")) == "agentMessage" &&
                              exactStringFromValue(valueMember(*state, "phase")) == "final_answer" &&
                              exactStringFromValue(valueMember(*state, "delivery")) != "async"))) {
                            answer = item;
                        }
                    }
                }
            }
        }
        if (answer && view.isCardContentVisible(answer)) {
            session.acknowledgeInspection(completedTurn);
        }
    }

    void ShellWidget::Impl::connectUi() {
        middle::ThreadPane::Actions threadActions;
        threadActions.newThread = [this] {
            beginNewThreadDialog();
        };
        threadActions.newGroupedThread = [this](std::string project, std::string section) {
            beginNewThreadDialog(std::move(project), std::move(section));
        };
        threadActions.browserChanged = [this] {
            pendingThreadPane = true;
            schedulePaneCommit();
        };
        threadActions.refreshGroups = [this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::RefreshThreadGroups, {}, {}, {}, {}},
                                                QStringLiteral("Groups could not be refreshed; try again.")));
        };
        threadActions.browse = [this](nlohmann::json parameters) {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::LoadThreadGroup, objectFromJson(parameters), {}, {}, {}},
                                                QStringLiteral("The thread page could not be requested; try again.")));
        };
        threadActions.manage = [this](nodegraph::RuntimeActionKind kind, nlohmann::json parameters) {
            static_cast<void>(sendRuntimeAction({kind, objectFromJson(parameters), {}, {}, {}},
                                                QStringLiteral("The group change was not admitted; try again.")));
        };
        threadActions.loadMore = [this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::LoadMoreThreads, {}, {}, {}, {}},
                                                QStringLiteral("More threads could not be requested; try again.")));
        };
        threadActions.hide = [this] {
            middleRegion->showSidebar(false);
        };
        const auto showTiming = [this](nodegraph::NodeRef target) {
            middleRegion->showInspector(true);
            middleRegion->inspector().showTiming(std::move(target));
        };
        threadActions.timing = showTiming;
        middleRegion->conversation().setTimingAction(showTiming);
        middleRegion->conversation().setAnswerAction([this](nodegraph::NodeRef item) {
            PendingRequestDescriptor request;
            request.kind = PendingRequestKind::UserInput;
            request.method = "agentMessage";
            std::string sourceId;
            const auto source = [&] {
                nlohmann::json questions = nullptr;
                auto read = session.nodeGraph().tryRead();
                if (read && read->live(item) && read->parent(read->parent(item)) == boundGraphThread) {
                    const auto state = read->state(item);
                    if (exactStringFromValue(valueMember(*state, "type")) == "agentMessage" &&
                        exactStringFromValue(valueMember(*state, "delivery")) == "async" && valueMember(*state, "questions")) {
                        questions = PendingRequestPolicy::asyncQuestionRequest(jsonFromValue(*valueMember(*state, "questions")));
                        sourceId = nodegraph::protocolCanonicalId(*state, item);
                    }
                }
                return std::pair{std::move(questions), read && ui::NodeGraphUiAdapter::canControlRequests(*read)};
            };
            request.raw = source().first;
            const auto thread = boundGraphThread;
            if (!request.raw.is_null()) {
                request.availability = PendingRequestAvailability::Actionable;
                static_cast<void>(
                    PendingRequestDialog::present(request, owner, nullptr, {}, [&](const PendingRequestSubmission& submission) {
                        const auto answer = PendingRequestPolicy::asyncQuestionAnswer(request.raw, submission, sourceId);
                        const auto [questions, canControl] = source();
                        const bool current = thread == boundGraphThread && questions == request.raw;
                        const bool admitted = current && canControl && answer && submitPrompt(text(*answer), {});
                        return admitted;
                    }));
                acknowledgeDetachedTargets();
            }
        });
        middleRegion->conversation().setTurnMenuAction([this](nodegraph::NodeRef item, QPoint position) {
            showTurnMenu(std::move(item), position);
        });
        threadActions.select = [this](const nodegraph::NodeRef& thread) {
            selectGraphThread(thread, ThreadSelectionOrigin::User);
        };
        threadActions.reload = [this](const nodegraph::NodeRef& thread) {
            if (!thread)
                return;
            nodegraph::NodeAction action{thread, nodegraph::NodeActionKind::Reload, {}, {}, {}, {}};
            static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Thread reload was not admitted; try again.")));
        };
        threadActions.changeWorkspace = [this](const nodegraph::NodeRef& thread) {
            changeWorkspaceDialog(thread);
        };
        threadActions.resume = [this](const nodegraph::NodeRef& thread) {
            static_cast<void>(
                sendNodeAction({thread, nodegraph::NodeActionKind::Resume, {}, {}, {}, {}}, QStringLiteral("Resume was not admitted.")));
        };
        threadActions.unsubscribe = [this](const nodegraph::NodeRef& thread) {
            static_cast<void>(sendNodeAction({thread, nodegraph::NodeActionKind::Unsubscribe, {}, {}, {}, {}},
                                             QStringLiteral("Unsubscribe was not admitted.")));
        };
        threadActions.resumeWithOptions = [this](const nodegraph::NodeRef& thread) {
            resumeThreadDialog(thread, false);
        };
        threadActions.changeDeveloperInstructions = [this](const nodegraph::NodeRef& thread) {
            resumeThreadDialog(thread, true);
        };
        threadActions.rename = [this](const nodegraph::NodeRef& thread) {
            if (thread)
                renameThreadDialog(thread);
        };
        threadActions.fork = [this](const nodegraph::NodeRef& thread) {
            if (!thread)
                return;
            const std::optional<NewThreadDraft> draft = suggestedForkDraft(thread);
            if (!draft) {
                showNotice(QStringLiteral("Thread state is busy; try Quick fork again."));
                return;
            }
            forkThread(thread, *draft, false);
        };
        threadActions.forkWithOptions = [this](const nodegraph::NodeRef& thread) {
            if (thread)
                beginForkThreadDialog(thread);
        };
        threadActions.toggleArchive = [this](const nodegraph::NodeRef& thread) {
            if (!thread)
                return;
            bool archived = false;
            if (auto read = session.nodeGraph().tryRead(); read && read->live(thread))
                archived = boolFromValue(valueMember(*read->state(thread), "archived"));
            else {
                showNotice(QStringLiteral("Thread state is busy; no archive action was sent."));
                return;
            }
            nodegraph::NodeAction action{
                thread, archived ? nodegraph::NodeActionKind::Unarchive : nodegraph::NodeActionKind::Archive, {}, {}, {}, {}};
            static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Archive request was not admitted; try again.")));
        };
        threadActions.remove = [this](const nodegraph::NodeRef& thread) {
            if (thread)
                confirmDeleteThread(thread);
        };
        const FileSelectionDialog::Access filesystem = [this] {
            return session.filesystemAccess();
        };
        threadActions.hasUnsentDraft = [this](const std::string& identity) {
            return middleRegion->composer().hasUnsentDraft(identity);
        };
        threadActions.filesystem = filesystem;
        middleRegion->threads().setActions(std::move(threadActions));

        middle::ComposerPane::Actions composerActions;
        composerActions.draftChanged = [this](const std::string& identity) {
            middleRegion->threads().updateDraftIndicator(identity);
        };
        composerActions.filesystem = filesystem;
        composerActions.workspace = [this] {
            const auto row = uiAdapter.threadRow(boundGraphThread);
            return row ? text(row->cwd) : newThreadDraft ? newThreadDraft->workspace : QString{};
        };
        composerActions.submit = [this](QString prompt, std::vector<AttachmentDraft> attachments) {
            const bool admitted = submitPrompt(std::move(prompt), std::move(attachments));
            if (admitted) {
                middleRegion->conversation().followLatest();
            }
            return admitted;
        };
        composerActions.stop = [this] {
            nodegraph::NodeRef turn = activeTurn();
            if (!turn) {
                showNotice(QStringLiteral("No active turn is available to stop."));
                return;
            }
            nodegraph::NodeAction action{turn, nodegraph::NodeActionKind::InterruptTurn, {}, {}, {}, {}};
            static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Stop request was not admitted; try again.")));
        };
        composerActions.attachmentError = [this](QString error) {
            showNotice(std::move(error));
        };
        composerActions.accept = [this] {
            respondToRenderedPending(&Impl::acceptPending);
        };
        composerActions.review = [this] {
            respondToRenderedPending(&Impl::reviewPending);
        };
        composerActions.deny = [this] {
            respondToRenderedPending(&Impl::rejectPending);
        };
        middleRegion->composer().setActions(std::move(composerActions));

        middleRegion->conversation().setLoadMoreAction([this](bool throughFirst) {
            if (boundGraphThread && !pendingConversation && !middleRegion->conversation().structuralStagingActive()) {
                const auto info = uiAdapter.conversationInfo(boundGraphThread);
                if (!info) {
                    showNotice(QStringLiteral("Conversation state is busy; no history request was sent."));
                } else if (!info->historyRequestPending && info->providerHasMore) {
                    nodegraph::NodeAction action{
                        boundGraphThread, nodegraph::NodeActionKind::LoadHistory, {}, {}, {{"throughFirst", throughFirst}}, {}};
                    static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("History request was not admitted; try again.")));
                }
            }
        });
        middleRegion->conversation().setPromptMaterializedAction([this](nodegraph::NodeRef localPrompt) {
            nodegraph::NodeAction action{std::move(localPrompt), nodegraph::NodeActionKind::PromptMaterialized, {}, {}, {}, {}};
            return sendNodeAction(std::move(action), {});
        });
        middleRegion->conversation().setPromptRecoveryAction([this](nodegraph::NodeRef prompt) {
            recoverPrompt(prompt);
        });
        middleRegion->conversation().setReconciliationFinishedAction(
            [this](const std::string& threadId, middle::ConversationView::ReconciliationResult result, bool selectionCommitted) {
                if (!boundGraphThread || boundGraphThread->id().canonical != threadId)
                    return;
                if (result == middle::ConversationView::ReconciliationResult::Rejected) {
                    appliedConversationRevision = 0;
                    routedConversationRevision = 0;
                    showNotice(QStringLiteral("Conversation data could not be presented; select Reload to retry."));
                } else if (selectionCommitted) {
                    pendingInspector = true;
                    pendingChrome = true;
                }
                schedulePaneCommit(true);
            });
        middleRegion->inspector().setRequestActions(
            [this](const nodegraph::NodeRef& target) {
                reviewPending(target);
            },
            [this](const nodegraph::NodeRef& target) {
                acceptPending(target);
            },
            [this](const nodegraph::NodeRef& target) {
                rejectPending(target);
            });
        middleRegion->inspector().setCatalogRefreshAction([this] {
            static_cast<void>(sendRuntimeAction({nodegraph::RuntimeActionKind::RefreshCatalogs, {}, {}, {}, {}},
                                                QStringLiteral("Catalog refresh was not admitted; try again.")));
        });
        middleRegion->inspector().setRefreshRequestedAction([this] {
            pendingInspector = true;
            schedulePaneCommit();
        });
        middleRegion->setPaneVisibilityAction([this](bool sidebarVisible, bool inspectorVisible) {
            restoreSidebarButton->setVisible(!sidebarVisible);
            restoreInspectorButton->setVisible(!inspectorVisible);
        });

        connect(restoreSidebarButton, &QPushButton::clicked, owner, [this] {
            middleRegion->showSidebar(true);
        });
        connect(restoreInspectorButton, &QPushButton::clicked, owner, [this] {
            middleRegion->showInspector(true);
            pendingInspector = true;
            schedulePaneCommit();
        });
        connect(requestButton, &QPushButton::clicked, owner, [this] {
            middleRegion->showInspector(true);
            middleRegion->inspector().tabs()->setCurrentIndex(3);
            pendingInspector = true;
            schedulePaneCommit();
        });
        connect(controllerButton, &QPushButton::clicked, owner, [this] {
            bool controller = false;
            auto read = session.nodeGraph().tryRead();
            if (!read) {
                showNotice(QStringLiteral("Connection state is busy; no controller request was sent."));
                return;
            }
            const nodegraph::NodeRef connection = read->find({nodegraph::NodeKind::Connection, "connection"});
            if (connection)
                controller = exactStringFromValue(valueMember(*read->state(connection), "role")) == "controller";
            read.reset();
            static_cast<void>(sendRuntimeAction(
                {controller ? nodegraph::RuntimeActionKind::ReleaseController : nodegraph::RuntimeActionKind::ClaimController,
                 {},
                 {},
                 {},
                 {}},
                QStringLiteral("Controller request was not admitted; try again.")));
        });
        qApp->installEventFilter(owner);
    }

    void ShellWidget::Impl::showNotice(QString message, bool error) {
        middleRegion->showNotice(std::move(message), error);
    }

    void ShellWidget::Impl::scheduleGraphBinding(bool immediate) {
        if (graphBindingScheduled)
            return;
        graphBindingScheduled = true;
        const auto token = alive;
        const int delay = immediate ? 0 : GraphRetryDelayMilliseconds;
        QTimer::singleShot(delay, owner, [this, token] {
            if (!token->load(std::memory_order_acquire))
                return;
            graphBindingScheduled = false;
            runGraphBinding();
        });
    }

    void ShellWidget::Impl::runGraphBinding() {
        if (!selectedGraphThreadId.empty()) {
            auto read = session.nodeGraph().tryRead();
            if (!read) {
                scheduleGraphBinding(false);
            } else {
                const auto selectedThread = read->find({nodegraph::NodeKind::Thread, selectedGraphThreadId});
                read.reset();
                if (selectedThread && selectedThread != boundGraphThread) {
                    bindGraphPanes(selectedThread);
                    nodegraph::NodeAction action{selectedThread, nodegraph::NodeActionKind::Hydrate, {}, {}, {}, {}};
                    static_cast<void>(
                        sendNodeAction(std::move(action), QStringLiteral("Thread loading was not admitted; select Reload to retry.")));
                }
            }
        }
    }

    void ShellWidget::Impl::bindGraphPanes(nodegraph::NodeRef selectedThread) {
        if (graphPanesBound && boundGraphThread == selectedThread) {
            render();
            return;
        }
        if (selectedThread && boundGraphThread != selectedThread)
            middleRegion->conversation().beginThreadSelection(selectedThread->id().canonical, selectedThread->incarnation());
        pendingConversationAuthorityReplacement = false;
        pendingStructuralConversationDelta.reset();
        boundGraphThread = std::move(selectedThread);
        middleRegion->inspector().clearTimingTarget();
        routedThreadRevision = 0;
        routedConversationRevision = 0;
        appliedConversationRevision = 0;
        graphPanesBound = true;
        pendingConversation = false;
        clearPendingConversationItems();
        std::uint64_t threadRevision = 0;
        if (auto threads = threadSnapshot(&threadRevision)) {
            middleRegion->threads().refresh(*threads);
            routedThreadRevision = threadRevision;
        }
        const bool conversationReady = refreshConversation();
        pendingInspector = false;
        const bool inspectorReady = refreshInspector();
        std::optional<ui::PendingRequestsSummary> requests = pendingRequestSummary();
        pendingChrome = !requests;
        if (requests)
            render(&*requests);
        // The immediate atomic bind already represents the newest graph state.
        // Any frame-coalesced work queued for the previous selection is obsolete.
        pendingThreadPane = false;
        pendingThreadRows.clear();
        if (!conversationReady) {
            pendingConversation = true;
            pendingConversationAuthorityReplacement = true;
        }
        pendingInspector |= !inspectorReady;
        if (pendingConversation || pendingInspector || pendingChrome)
            schedulePaneCommit();
    }

    bool ShellWidget::Impl::refreshConversation() {
        if (!boundGraphThread) {
            static_cast<void>(middleRegion->conversation().reconcile({}));
            return true;
        }

        const auto info = uiAdapter.conversationInfo(boundGraphThread);
        if (!info)
            return false;
        const std::string& threadId = boundGraphThread->id().canonical;
        middleRegion->conversation().setHistoryRequestPending(threadId, info->historyRequestPending);

        if (!info->readyForDisplay) {
            if (!info->hydrationFailed) {
                middleRegion->conversation().beginThreadSelection(threadId, boundGraphThread->incarnation());
                return true;
            }
            middleRegion->conversation().setEmptyMessage(QStringLiteral("Thread loading failed. Select Reload to retry."));
            middle::ConversationSnapshot failed;
            failed.threadId = threadId;
            static_cast<void>(middleRegion->conversation().reconcile(failed));
            return true;
        }

        middleRegion->conversation().setEmptyMessage(QStringLiteral("No materialized activity."));
        requestConversationSnapshot();
        return true;
    }

    void ShellWidget::Impl::requestConversationSnapshot() {
        requestConversationProjection(true);
    }

    void ShellWidget::Impl::requestConversationRescan() {
        const bool needsSnapshot = !boundGraphThread ||
                                   middleRegion->conversation().presentedThreadId() != boundGraphThread->id().canonical ||
                                   appliedConversationRevision == 0;
        requestConversationProjection(needsSnapshot);
    }

    void ShellWidget::Impl::requestConversationProjection(bool fullSnapshot) {
        conversationProjectionRequested = true;
        conversationFullProjectionRequested |= fullSnapshot;
        ++conversationProjectionScheduleGeneration;
        if (conversationProjectionInFlight)
            return;
        const auto token = alive;
        const std::uint64_t generation = conversationProjectionScheduleGeneration;
        QTimer::singleShot(fullSnapshot ? 0 : ConversationProjectionQuietMilliseconds, Qt::PreciseTimer, owner, [this, token, generation] {
            if (!token->load(std::memory_order_acquire))
                return;
            if (generation != conversationProjectionScheduleGeneration)
                return;
            startConversationSnapshot();
        });
    }

    void ShellWidget::Impl::startConversationSnapshot() {
        if (!boundGraphThread)
            return;
        if (conversationProjectionInFlight) {
            conversationProjectionRequested = true;
            return;
        }
        const auto info = uiAdapter.conversationInfo(boundGraphThread);
        if (!info || (info->historyRequestPending && !info->readyForDisplay)) {
            if (info)
                middleRegion->conversation().setHistoryRequestPending(boundGraphThread->id().canonical, info->historyRequestPending);
            // A failed tryRead has no completion event to wake the pending projection.
            requestConversationProjection(false);
            return;
        }
        middleRegion->conversation().setHistoryRequestPending(boundGraphThread->id().canonical, info->historyRequestPending);
        middleRegion->conversation().setProviderHasMore(boundGraphThread->id().canonical, info->providerHasMore);
        conversationProjectionInFlight = true;
        conversationProjectionRequested = false;
        const bool fullSnapshot = conversationFullProjectionRequested;
        conversationFullProjectionRequested = false;
        const std::uint64_t afterRevision = appliedConversationRevision;
        const nodegraph::NodeRef requestedThread = boundGraphThread;
        const ui::NodeGraphUiAdapter adapter = uiAdapter;
        const auto token = alive;
        projectionPool.start([this, requestedThread, adapter, token, fullSnapshot, afterRevision] {
            std::uint64_t graphRevision = 0;
            auto snapshot =
                fullSnapshot ? adapter.conversation(requestedThread, &graphRevision) : std::optional<middle::ConversationSnapshot>{};
            auto delta = fullSnapshot ? std::optional<middle::ConversationDelta>{}
                                      : adapter.conversationDeltaSince(requestedThread, afterRevision, &graphRevision);
            QMetaObject::invokeMethod(
                qApp,
                [this,
                 requestedThread,
                 graphRevision,
                 snapshot = std::move(snapshot),
                 delta = std::move(delta),
                 fullSnapshot,
                 token]() mutable {
                    if (!token->load(std::memory_order_acquire))
                        return;
                    conversationProjectionInFlight = false;
                    if (requestedThread != boundGraphThread) {
                        if (conversationProjectionRequested)
                            requestConversationSnapshot();
                        return;
                    }
                    const auto currentInfo = uiAdapter.conversationInfo(requestedThread);
                    if ((fullSnapshot && !snapshot) || (!fullSnapshot && !delta) || !currentInfo ||
                        (currentInfo->historyRequestPending && !currentInfo->readyForDisplay)) {
                        conversationProjectionRequested = true;
                        conversationFullProjectionRequested |= fullSnapshot;
                        QTimer::singleShot(GraphRetryDelayMilliseconds, owner, [this] {
                            requestConversationProjection(false);
                        });
                        return;
                    }
                    if (conversationProjectionRequested || graphRevision < routedConversationRevision ||
                        (!fullSnapshot && pendingStructuralConversationDelta)) {
                        requestConversationProjection(fullSnapshot);
                    } else if (fullSnapshot) {
                        const auto disposition = middleRegion->conversation().reconcileStaged(std::move(*snapshot));
                        if (disposition == middle::ConversationView::SnapshotDisposition::Admitted) {
                            routedConversationRevision = graphRevision;
                            pendingConversation = false;
                            pendingConversationAuthorityReplacement = false;
                            pendingStructuralConversationDelta.reset();
                            clearPendingConversationItems();
                        } else if (disposition == middle::ConversationView::SnapshotDisposition::Retryable) {
                            requestConversationSnapshot();
                        }
                    } else {
                        routedConversationRevision = graphRevision;
                        middleRegion->conversation().setProviderHasMore(requestedThread->id().canonical, delta->providerHasMore);
                        if (!delta->rows.empty() || !delta->removals.empty()) {
                            pendingStructuralConversationDelta = std::move(*delta);
                            pendingConversation = true;
                        }
                        schedulePaneCommit();
                    }
                },
                Qt::QueuedConnection);
        });
    }

    bool ShellWidget::Impl::refreshInspector() {
        middle::InspectorPane& pane = middleRegion->inspector();
        const std::optional<ui::InspectorProjection> projection = pane.currentProjection();
        if (!projection)
            return true;
        if (*projection == ui::InspectorProjection::Requests) {
            ui::InspectorSnapshot snapshot;
            snapshot.threadIncarnation = boundGraphThread ? boundGraphThread->incarnation() : 0;
            auto requests = pendingRequestPage(pane.rowRequest(*projection));
            if (!requests)
                return false;
            snapshot.requests = std::move(*requests);
            pane.refresh(snapshot, *projection);
            return true;
        }
        nodegraph::NodeRef inspectorThread = boundGraphThread;
        if (inspectorThread) {
            const auto info = uiAdapter.conversationInfo(inspectorThread);
            if (!info)
                return false;
            const std::string& presentedThreadId = middleRegion->conversation().presentedThreadId();
            if (!presentedThreadId.empty() && presentedThreadId != inspectorThread->id().canonical && !info->hydrationFailed)
                return true;
            if (!info->readyForDisplay)
                inspectorThread.reset();
        }
        requestInspectorProjection(inspectorThread, *projection, pane.rowRequest(*projection));
        return true;
    }

    void ShellWidget::Impl::requestInspectorProjection(nodegraph::NodeRef thread,
                                                       ui::InspectorProjection projection,
                                                       ui::InspectorRowRequest request) {
        requestedInspectorThread = std::move(thread);
        requestedInspectorProjection = projection;
        requestedInspectorRows = std::move(request);
        inspectorProjectionRequested = true;
        ++inspectorProjectionGeneration;
        if (!inspectorProjectionInFlight)
            startInspectorProjection();
    }

    void ShellWidget::Impl::startInspectorProjection() {
        if (!inspectorProjectionRequested || inspectorProjectionInFlight)
            return;
        inspectorProjectionRequested = false;
        inspectorProjectionInFlight = true;
        const std::uint64_t generation = inspectorProjectionGeneration;
        const nodegraph::NodeRef thread = requestedInspectorThread;
        const ui::InspectorProjection projection = requestedInspectorProjection;
        const ui::InspectorRowRequest request = requestedInspectorRows;
        const ui::NodeGraphUiAdapter adapter = uiAdapter;
        const auto token = alive;
        projectionPool.start([this, thread, projection, request, adapter, token, generation] {
            auto snapshot = adapter.inspector(thread, projection, request);
            if (snapshot)
                middle::InspectorPane::prepareMarkdown(*snapshot);
            QMetaObject::invokeMethod(
                qApp,
                [this, thread, projection, snapshot = std::move(snapshot), token, generation]() mutable {
                    if (!token->load(std::memory_order_acquire))
                        return;
                    inspectorProjectionInFlight = false;
                    middle::InspectorPane& pane = middleRegion->inspector();
                    const std::optional currentProjection = pane.currentProjection();
                    const bool current = generation == inspectorProjectionGeneration && thread == boundGraphThread && currentProjection &&
                                         *currentProjection == projection;
                    if (current && snapshot) {
                        pane.refresh(*snapshot, projection);
                    } else if (current && !snapshot) {
                        inspectorProjectionRequested = true;
                    }
                    if (inspectorProjectionRequested)
                        startInspectorProjection();
                },
                Qt::QueuedConnection);
        });
    }

    void ShellWidget::Impl::queueConversationRoute(const ui::NodeGraphUiAdapter::ConversationRoute& route) {
        if (route.historyRequestPending && boundGraphThread)
            middleRegion->conversation().setHistoryRequestPending(boundGraphThread->id().canonical, *route.historyRequestPending);
        if (route.providerHasMore && boundGraphThread)
            middleRegion->conversation().setProviderHasMore(boundGraphThread->id().canonical, *route.providerHasMore);
        if (route.historyRequestPending && !*route.historyRequestPending && conversationProjectionRequested)
            requestConversationSnapshot();
        if (route.authorityReplacement) {
            pendingConversation = false;
            pendingConversationAuthorityReplacement = false;
            pendingStructuralConversationDelta.reset();
            clearPendingConversationItems();
            requestConversationSnapshot();
            return;
        }
        if (route.affected) {
            routedConversationRevision = std::max(routedConversationRevision, route.graphRevision);
        }
        if (route.structural && !route.items.empty()) {
            pendingConversation = true;
        }
        if (route.affected && !pendingConversationAuthorityReplacement) {
            for (const nodegraph::NodeRef& item : route.items) {
                if (item && pendingConversationItemKeys.insert(item.get()).second)
                    pendingConversationItems.push_back(item);
            }
        }
    }

    void ShellWidget::Impl::clearPendingConversationItems() {
        pendingConversationItems.clear();
        pendingConversationItemKeys.clear();
    }

    void ShellWidget::Impl::popPendingConversationItem() {
        pendingConversationItemKeys.erase(pendingConversationItems.front().get());
        pendingConversationItems.pop_front();
    }

    bool ShellWidget::Impl::uiRetainsTarget(const nodegraph::NodeRef& target) const noexcept {
        if (!target)
            return false;
        if (boundGraphThread == target || reviewedRequest == target || retainedRenames.contains(target.get()) ||
            localPendingRequests.contains(target))
            return true;
        if (std::ranges::find(pendingThreadRows, target) != pendingThreadRows.end() || pendingConversationItemKeys.contains(target.get()))
            return true;
        if (pendingStructuralConversationDelta) {
            const middle::ConversationDelta& delta = *pendingStructuralConversationDelta;
            if (std::ranges::any_of(delta.presentations,
                                    [&target](const auto& card) {
                                        return card.target == target;
                                    }) ||
                std::ranges::any_of(delta.rows,
                                    [&target](const auto& row) {
                                        return row.placement.card.target == target;
                                    }) ||
                std::ranges::find(delta.removals, target) != delta.removals.end() ||
                std::ranges::any_of(delta.materializedPrompts, [&target](const auto& prompt) {
                    return prompt.prompt == target;
                }))
                return true;
        }
        return middleRegion->threads().retainsTarget(target) || middleRegion->conversation().retainsTarget(target) ||
               middleRegion->inspector().retainsTarget(target);
    }

    void ShellWidget::Impl::acknowledgeDetachedTargets() {
        std::vector<nodegraph::NodeRef> detached;
        for (auto iterator = pendingUiDetachments.begin(); iterator != pendingUiDetachments.end();) {
            if (uiRetainsTarget(iterator->second)) {
                ++iterator;
                continue;
            }
            detached.push_back(std::move(iterator->second));
            iterator = pendingUiDetachments.erase(iterator);
        }
        if (!detached.empty())
            session.acknowledgeUiDetached(detached);
    }

    void ShellWidget::Impl::schedulePaneCommit(bool immediate) {
        if (paneCommitScheduled)
            return;
        paneCommitScheduled = true;
        const auto token = alive;
        QTimer::singleShot(immediate ? 0 : 16, Qt::PreciseTimer, owner, [this, token] {
            if (!token->load(std::memory_order_acquire))
                return;
            paneCommitScheduled = false;
            commitPendingPanes();
        });
    }

    void ShellWidget::Impl::commitPendingPanes() {
        QElapsedTimer commitTiming;
        commitTiming.start();
        const auto hasFrameBudget = [&] {
            return commitTiming.elapsed() < PaneCommitBudgetMilliseconds;
        };
        owner->setProperty("paneCommitInvocations", owner->property("paneCommitInvocations").toULongLong() + 1);
        owner->setProperty("conversationPresentationRowsInLastPass", qulonglong{0});
        bool retry = false;
        middleRegion->inspector().flushProtocolPresentation();
        if (hasFrameBudget() && !pendingThreadPane && !pendingThreadRows.empty()) {
            while (!pendingThreadRows.empty() && hasFrameBudget()) {
                const auto row = uiAdapter.threadRow(pendingThreadRows.front());
                if (!row || !middleRegion->threads().applyRowPresentation(*row)) {
                    pendingThreadPane = true;
                    break;
                }
                pendingThreadRows.pop_front();
            }
            if (!pendingThreadPane) {
                ++threadPaneRoutes;
                owner->setProperty("threadPaneRoutes", static_cast<qulonglong>(threadPaneRoutes));
                owner->setProperty("targetedThreadPaneRoutes", owner->property("targetedThreadPaneRoutes").toULongLong() + 1);
            }
        }
        if (hasFrameBudget() && pendingThreadPane) {
            std::uint64_t graphRevision = 0;
            if (auto threads = threadSnapshot(&graphRevision)) {
                pendingThreadPane = false;
                pendingThreadRows.clear();
                routedThreadRevision = graphRevision;
                ++threadPaneRoutes;
                owner->setProperty("threadPaneRoutes", static_cast<qulonglong>(threadPaneRoutes));
                middleRegion->threads().refresh(*threads);
            } else {
                retry = true;
            }
        }
        if (hasFrameBudget() && !pendingConversation && !pendingConversationItems.empty() && boundGraphThread) {
            const std::size_t requestedRows = std::min(ConversationPresentationRowsPerPass, pendingConversationItems.size());
            std::vector<nodegraph::NodeRef> items;
            items.reserve(requestedRows);
            auto pending = pendingConversationItems.begin();
            for (std::size_t index = 0; index < requestedRows; ++index, ++pending)
                items.push_back(*pending);
            auto delta = uiAdapter.conversationDelta(boundGraphThread, items, false);
            std::size_t appliedRows = delta ? delta->presentations.size() : 0;
            const bool projected = delta.has_value();
            const bool applied = delta && middleRegion->conversation().applyConversationDelta(std::move(*delta));
            if (!applied)
                appliedRows = 0;
            if (applied) {
                for (std::size_t index = 0; index < requestedRows; ++index)
                    popPendingConversationItem();
            } else if (projected) {
                pendingConversation = true;
            } else {
                retry = true;
            }
            owner->setProperty("conversationPresentationRowsInLastPass", static_cast<qulonglong>(appliedRows));
            owner->setProperty("conversationPresentationRowsProcessed",
                               owner->property("conversationPresentationRowsProcessed").toULongLong() +
                                   static_cast<qulonglong>(appliedRows));
            owner->setProperty(
                "conversationPresentationMaxRowsPerPass",
                std::max(owner->property("conversationPresentationMaxRowsPerPass").toULongLong(), static_cast<qulonglong>(appliedRows)));
            if (appliedRows != 0) {
                ++conversationRoutes;
                owner->setProperty("conversationRoutes", static_cast<qulonglong>(conversationRoutes));
                owner->setProperty("targetedConversationRoutes", owner->property("targetedConversationRoutes").toULongLong() + 1);
            }
            if (applied && !pendingConversationItems.empty())
                owner->setProperty("conversationPresentationDeferredPasses",
                                   owner->property("conversationPresentationDeferredPasses").toULongLong() + 1);
        }
        if (hasFrameBudget() && pendingStructuralConversationDelta && !middleRegion->conversation().structuralStagingActive()) {
            middle::ConversationDelta delta = std::move(*pendingStructuralConversationDelta);
            pendingStructuralConversationDelta.reset();
            if (middleRegion->conversation().applyConversationDelta(std::move(delta))) {
                pendingConversation = !pendingConversationItems.empty();
                pendingConversationAuthorityReplacement = false;
                ++conversationRoutes;
                owner->setProperty("conversationRoutes", static_cast<qulonglong>(conversationRoutes));
                owner->setProperty("targetedConversationRoutes", owner->property("targetedConversationRoutes").toULongLong() + 1);
            } else {
                pendingConversation = true;
                pendingConversationAuthorityReplacement = true;
                clearPendingConversationItems();
            }
        }
        if (hasFrameBudget() && pendingConversation && !pendingConversationAuthorityReplacement && !pendingStructuralConversationDelta &&
            !pendingConversationItems.empty() && boundGraphThread && !middleRegion->conversation().structuralStagingActive()) {
            const std::size_t requestedRows = std::min(ConversationPresentationRowsPerPass, pendingConversationItems.size());
            std::vector<nodegraph::NodeRef> items;
            items.reserve(requestedRows);
            auto pending = pendingConversationItems.begin();
            for (std::size_t index = 0; index < requestedRows; ++index, ++pending)
                items.push_back(*pending);
            auto delta = uiAdapter.conversationDelta(boundGraphThread, items, true);
            if (delta) {
                pendingStructuralConversationDelta = std::move(*delta);
                for (std::size_t index = 0; index < requestedRows; ++index)
                    popPendingConversationItem();
            } else {
                retry = true;
            }
        }
        if (hasFrameBudget() && pendingConversation && pendingConversationAuthorityReplacement &&
            !middleRegion->conversation().structuralStagingActive()) {
            const bool authorityReplacement = pendingConversationAuthorityReplacement;
            pendingConversation = false;
            pendingConversationAuthorityReplacement = false;
            pendingStructuralConversationDelta.reset();
            clearPendingConversationItems();
            if (refreshConversation()) {
                ++conversationRoutes;
                owner->setProperty("conversationRoutes", static_cast<qulonglong>(conversationRoutes));
            } else {
                pendingConversation = true;
                pendingConversationAuthorityReplacement = authorityReplacement;
                retry = true;
            }
        }
        const bool conversationWorkPending = pendingConversation || pendingStructuralConversationDelta || !pendingConversationItems.empty();
        const bool staging = middleRegion->conversation().structuralStagingActive();
        if (!conversationWorkPending && !staging && !conversationProjectionRequested && !conversationProjectionInFlight) {
            appliedConversationRevision = routedConversationRevision;
        }
        if (hasFrameBudget() && pendingInspector) {
            pendingInspector = false;
            if (refreshInspector()) {
                ++inspectorRoutes;
                owner->setProperty("inspectorRoutes", static_cast<qulonglong>(inspectorRoutes));
            } else {
                pendingInspector = true;
                retry = true;
            }
        }
        if (hasFrameBudget() && pendingChrome) {
            const std::optional<ui::PendingRequestsSummary> projectedRequests = pendingRequestSummary();
            if (projectedRequests) {
                pendingChrome = false;
                render(&*projectedRequests);
            } else {
                retry = true;
            }
        }
        acknowledgeDetachedTargets();
        if (retry || pendingThreadPane || !pendingThreadRows.empty() || (conversationWorkPending && !staging) || pendingInspector ||
            pendingChrome) {
            schedulePaneCommit();
        }
    }

    bool ShellWidget::Impl::handleGraphChanged(const nodegraph::GraphChanged& change) {
        auto read = session.nodeGraph().tryRead();
        if (!read)
            return false;
        const bool requestsChanged = uiAdapter.inspectorAffected(change, boundGraphThread, ui::InspectorProjection::Requests, *read);
        const bool updateChrome = requestsChanged || shellChromeAffected(change, *read, boundGraphThread);
        const bool providerReset = change.providerAuthorityRevision != 0;
        const bool authorityAdvanced = change.providerAuthorityRevision > observedProviderAuthorityRevision;
        if (authorityAdvanced)
            observedProviderAuthorityRevision = change.providerAuthorityRevision;
        for (const nodegraph::NodeRef& removed : change.removed) {
            if (!removed)
                continue;
            pendingUiDetachments.insert_or_assign(removed.get(), removed);
            if (removed->id().kind == nodegraph::NodeKind::Thread) {
                middleRegion->conversation().forgetThreadPresentation(removed->id().canonical, removed->incarnation());
                middleRegion->composer().forgetThreadDraft(removed->id().canonical, removed->incarnation());
            }
            if (removed->id().kind == nodegraph::NodeKind::Interaction)
                localPendingRequests.erase(removed);
            retainedRenames.erase(removed.get());
        }
        bool staleBoundThread = false;
        if (authorityAdvanced && change.rescanRequired && boundGraphThread) {
            staleBoundThread = read->find(boundGraphThread->id()) != boundGraphThread;
        }
        const nodegraph::NodeRef removedBoundThread =
            boundGraphThread && (staleBoundThread || std::ranges::find(change.removed, boundGraphThread) != change.removed.end())
                ? boundGraphThread
                : nodegraph::NodeRef{};
        if (change.rescanRequired) {
            if (boundGraphThread) {
                requestConversationRescan();
            }
        } else {
            ui::NodeGraphUiAdapter::ConversationRoute conversationRoute = uiAdapter.conversationRoute(change, boundGraphThread, *read);
            for (const nodegraph::NodeRef& removed : change.removed) {
                if (!removed || !middleRegion->conversation().retainsTarget(removed) ||
                    std::ranges::find(conversationRoute.items, removed) != conversationRoute.items.end())
                    continue;
                conversationRoute.affected = true;
                conversationRoute.structural = true;
                conversationRoute.items.push_back(removed);
            }
            queueConversationRoute(conversationRoute);
        }
        middle::InspectorPane& inspectorPane = middleRegion->inspector();
        const std::optional<ui::InspectorProjection> inspectorProjection = inspectorPane.currentProjection();
        const ThreadPaneRoute threads = requestsChanged && !change.childListsChanged.empty()
                                            ? ThreadPaneRoute{true, true, {}}
                                            : threadPaneRoute(change,
                                                              *read,
                                                              middleRegion->threads().currentSortCriterion(),
                                                              middleRegion->threads().browserOptions().grouping,
                                                              routedThreadRevision);
        if (threads.structural) {
            pendingThreadPane = true;
            pendingThreadRows.clear();
        } else if (threads.affected && !pendingThreadPane) {
            for (const nodegraph::NodeRef& thread : threads.rows)
                if (std::ranges::find(pendingThreadRows, thread) == pendingThreadRows.end())
                    pendingThreadRows.push_back(thread);
        }
        if (!threads.structural)
            routedThreadRevision = std::max(routedThreadRevision, threads.graphRevision);
        pendingInspector = pendingInspector || (inspectorPane.isVisible() && inspectorProjection &&
                                                (*inspectorProjection == ui::InspectorProjection::Requests
                                                     ? requestsChanged
                                                     : uiAdapter.inspectorAffected(change, boundGraphThread, *inspectorProjection, *read)));
        pendingChrome = pendingChrome || updateChrome;
        const bool fallbackAffected = graphUiFallbackAffected(change, *read);
        read.reset();
        if (authorityAdvanced && newThreadDraft) {
            readThreadDefaults();
        }
        if (fallbackAffected)
            reconcileGraphUiFallback();

        // Promotion may already have rebound a removed optimistic thread. Otherwise
        // clear all pane-held references synchronously before FrontendSession can
        // acknowledge retirement. Preserve the canonical selection only across a
        // provider generation reset so recreation can trigger one fresh hydration.
        if (removedBoundThread && boundGraphThread == removedBoundThread) {
            if (!providerReset)
                selectedGraphThreadId.clear();
            bindGraphPanes({});
        }

        acknowledgeDetachedTargets();

        // The graph retains removed identities until commitPendingPanes has
        // detached every presentation reference and acknowledges that lifetime.
        // Visible reconciliation therefore remains frame-coalesced for removals as
        // well as ordinary state traffic.
        if (pendingThreadPane || !pendingThreadRows.empty() || pendingConversation || !pendingConversationItems.empty() ||
            pendingInspector || pendingChrome || !pendingUiDetachments.empty())
            schedulePaneCommit();
        if (authorityAdvanced)
            observedProviderAuthorityRevision =
                std::max(observedProviderAuthorityRevision, middleRegion->composer().turnSettings().context().providerAuthorityRevision);

        const bool selectedChanged =
            !graphPanesBound || change.rescanRequired ||
            (!boundGraphThread && !selectedGraphThreadId.empty() &&
             std::ranges::any_of(change.affected,
                                 [this](const auto& node) {
                                     return node && node->id().kind == nodegraph::NodeKind::Thread &&
                                            node->id().canonical == selectedGraphThreadId;
                                 })) ||
            std::ranges::any_of(change.removed, [this](const auto& node) {
                return node && node->id().kind == nodegraph::NodeKind::Thread && node->id().canonical == selectedGraphThreadId;
            });
        if (selectedChanged)
            scheduleGraphBinding();
        return true;
    }

    void ShellWidget::Impl::reconcileGraphUiFallback() {
        std::string notice;
        bool noticeError = true;
        std::uint64_t noticeSerial = lastNoticeSerial;
        nodegraph::NodeRef selection;
        std::uint64_t selectionSerial = lastSelectionSerial;
        if (auto read = session.nodeGraph().tryRead()) {
            const auto considerNotice = [&](std::string_view id) {
                if (const nodegraph::NodeRef node = read->find({nodegraph::NodeKind::Notice, std::string(id)})) {
                    const auto state = read->state(node);
                    const std::int64_t rawSerial = signedIntegerFromValue(valueMember(*state, "noticeSerial")).value_or(0);
                    if (rawSerial > 0 && static_cast<std::uint64_t>(rawSerial) > noticeSerial) {
                        noticeSerial = static_cast<std::uint64_t>(rawSerial);
                        notice = exactStringFromValue(valueMember(*state, "noticeText"));
                        if (notice.empty())
                            notice = exactStringFromValue(valueMember(*state, "message"));
                        noticeError = exactStringFromValue(valueMember(*state, "severity")) != "warning";
                    }
                }
            };
            considerNotice("local-worker-notice");
            considerNotice("provider-notice");
            if (const nodegraph::NodeRef runtime = read->find({nodegraph::NodeKind::Runtime, "runtime"})) {
                const auto state = read->state(runtime);
                const std::int64_t rawSerial = signedIntegerFromValue(valueMember(*state, "uiSelectionSerial")).value_or(0);
                if (rawSerial > 0 && static_cast<std::uint64_t>(rawSerial) > lastSelectionSerial) {
                    const std::vector<nodegraph::NodeRef> targets = read->related(runtime, nodegraph::RelationKind::UiSelectionTarget);
                    if (!targets.empty() && read->live(targets.front())) {
                        selectionSerial = static_cast<std::uint64_t>(rawSerial);
                        selection = targets.front();
                    }
                }
            }
        } else {
            if (!graphFallbackScheduled) {
                graphFallbackScheduled = true;
                const auto token = alive;
                QTimer::singleShot(GraphRetryDelayMilliseconds, owner, [this, token] {
                    if (!token->load(std::memory_order_acquire))
                        return;
                    graphFallbackScheduled = false;
                    reconcileGraphUiFallback();
                });
            }
            return;
        }

        if (noticeSerial > lastNoticeSerial) {
            lastNoticeSerial = noticeSerial;
            if (!notice.empty())
                showNotice(text(notice), noticeError);
        }
        if (selection && selectionSerial > lastSelectionSerial) {
            lastSelectionSerial = selectionSerial;
            selectGraphThread(std::move(selection), ThreadSelectionOrigin::Graph, selectionSerial);
        }
    }

    void ShellWidget::Impl::selectGraphThread(nodegraph::NodeRef thread, ThreadSelectionOrigin origin, std::uint64_t graphSerial) {
        if (thread && thread->id().kind == nodegraph::NodeKind::Thread) {
            auto read = session.nodeGraph().tryRead();
            if (!read) {
                QTimer::singleShot(GraphRetryDelayMilliseconds, owner, [this, thread = std::move(thread), origin, graphSerial]() mutable {
                    selectGraphThread(std::move(thread), origin, graphSerial);
                });
            } else if (read->live(thread)) {
                const auto state = read->state(thread);
                const std::string creationCorrelation = exactStringFromValue(valueMember(*state, "creationCorrelation"));
                const bool local = boolFromValue(valueMember(*state, "local"));
                const bool selectedCreation =
                    !creationCorrelation.empty() && boundGraphThread && read->contains(boundGraphThread) &&
                    exactStringFromValue(valueMember(*read->state(boundGraphThread), "creationCorrelation")) == creationCorrelation;
                read.reset();
                const auto visible = middleRegion->threads().visiblySelectedThread();
                bool selected = origin == ThreadSelectionOrigin::User ? visible && visible->target == thread
                                                                      : graphSerial == 0 || graphSerial == lastSelectionSerial;
                if (selected) {
                    const std::string targetId = thread->id().canonical;
                    const bool ownsCreation = !creationCorrelation.empty() && creationCorrelation == creationDraftCorrelation;
                    if (!local && !creationCorrelation.empty()) {
                        middleRegion->composer().promoteThreadDraft(
                            ui::threadPresentationKey(targetId, creationCorrelation), targetId, thread->incarnation());
                    }
                    if (origin == ThreadSelectionOrigin::Graph && !creationCorrelation.empty()) {
                        selected = ownsCreation ? selectedGraphThreadId.empty() || selectedGraphThreadId == targetId || selectedCreation
                                                : creationDraftCorrelation.empty();
                        if (ownsCreation && !local) {
                            creationDraftCorrelation.clear();
                        }
                    }
                    if (selected) {
                        if (origin == ThreadSelectionOrigin::User && newThreadDraft) {
                            middleRegion->composer().forgetThreadDraft(ui::threadPresentationKey(DraftThreadId, creationDraftCorrelation));
                            middleRegion->threads().discardOptimisticThread(DraftThreadId);
                            creationDraftCorrelation.clear();
                        }
                        newThreadDraft.reset();
                        selectedGraphThreadId = targetId;
                        bindGraphPanes(thread);
                        if (origin == ThreadSelectionOrigin::User) {
                            hydrateSelectedThreadIfNeeded(std::move(thread));
                        }
                    }
                }
            }
        }
    }

    void ShellWidget::Impl::handleProtocolDiagnostic(const nodegraph::ProtocolDiagnostic& diagnostic) {
        if (middleRegion->inspector().appendProtocolDiagnostic(diagnostic))
            schedulePaneCommit();
    }

    bool ShellWidget::Impl::sendNodeAction(nodegraph::NodeAction action, QString rejection) {
        const nodegraph::ChannelSendStatus status = session.sendNodeAction(action);
        if (!nodegraph::deliveryGuaranteed(status)) {
            if (!rejection.isEmpty())
                showNotice(std::move(rejection));
            return false;
        }
        if (nodegraph::wakeFailed(status))
            showNotice(QStringLiteral("The action was admitted after a worker wake-up failure; bounded "
                                      "fallback delivery is active."));
        return true;
    }

    bool ShellWidget::Impl::sendRuntimeAction(nodegraph::RuntimeAction action, QString rejection) {
        const nodegraph::ChannelSendStatus status = session.sendRuntimeAction(action);
        if (!nodegraph::deliveryGuaranteed(status)) {
            if (!rejection.isEmpty())
                showNotice(std::move(rejection));
            return false;
        }
        if (nodegraph::wakeFailed(status))
            showNotice(QStringLiteral("The action was admitted after a worker wake-up failure; bounded "
                                      "fallback delivery is active."));
        return true;
    }

    void ShellWidget::Impl::hydrateSelectedThreadIfNeeded(nodegraph::NodeRef thread) {
        if (!thread || boundGraphThread != thread)
            return;
        auto read = session.nodeGraph().tryRead();
        if (!read) {
            QTimer::singleShot(GraphRetryDelayMilliseconds, owner, [this, thread = std::move(thread)]() mutable {
                hydrateSelectedThreadIfNeeded(std::move(thread));
            });
            return;
        }
        if (!read->live(thread))
            return;
        const bool recoveryOnly = boolFromValue(valueMember(*read->state(thread), "recoveryOnly"));
        read.reset();
        if (recoveryOnly)
            return;
        nodegraph::NodeAction action{std::move(thread), nodegraph::NodeActionKind::Hydrate, {}, {}, {}, {}};
        static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Thread loading was not admitted; select Reload to retry.")));
    }

    nodegraph::NodeRef ShellWidget::Impl::activeTurn() const {
        if (!boundGraphThread)
            return {};
        auto read = session.nodeGraph().tryRead();
        if (!read || !read->live(boundGraphThread))
            return {};
        nodegraph::NodeRef indexed = read->relatedAt(boundGraphThread, nodegraph::RelationKind::ActiveTurn, 0);
        if (indexed && indexed->id().kind == nodegraph::NodeKind::Turn)
            return indexed;
        return {};
    }

    void ShellWidget::Impl::applyLocalPending(PendingRequestDescriptor& request) {
        const auto local = localPendingRequests.find(request.target);
        if (local == localPendingRequests.end())
            return;
        if (local->second.awaitingResponseAfter && request.responseRevision > *local->second.awaitingResponseAfter) {
            localPendingRequests.erase(local);
            return;
        }
        request.retainedSubmission = local->second.submission;
        if (local->second.awaitingResponseAfter)
            request.availability = PendingRequestAvailability::Submitting;
    }

    std::optional<ui::PendingRequestsSummary> ShellWidget::Impl::pendingRequestSummary(bool* busy) {
        if (busy)
            *busy = false;
        std::vector<nodegraph::NodeRef> localTargets;
        localTargets.reserve(localPendingRequests.size());
        for (const auto& [target, local] : localPendingRequests) {
            static_cast<void>(local);
            localTargets.push_back(target);
        }
        if (reviewedRequest)
            localTargets.push_back(reviewedRequest);
        auto summary = uiAdapter.pendingRequestSummary(
            boundGraphThread ? std::string_view(boundGraphThread->id().canonical) : std::string_view{}, localTargets);
        if (!summary) {
            if (busy)
                *busy = true;
            return std::nullopt;
        }
        for (PendingRequestDescriptor& request : summary->candidates)
            applyLocalPending(request);
        std::erase_if(localPendingRequests, [&](const auto& local) {
            return std::ranges::none_of(summary->candidates, [&](const auto& request) {
                return request.target == local.first;
            });
        });
        return summary;
    }

    std::optional<ui::InspectorPageSnapshot> ShellWidget::Impl::pendingRequestPage(const ui::InspectorRowRequest& request, bool* busy) {
        if (busy)
            *busy = false;
        auto page = uiAdapter.pendingRequests(request);
        if (!page) {
            if (busy)
                *busy = true;
            return std::nullopt;
        }
        const auto apply = [this](ui::InspectorRow& row) {
            if (auto* pending = std::get_if<PendingRequestDescriptor>(&row.value))
                applyLocalPending(*pending);
        };
        for (ui::InspectorRow& row : page->rows)
            apply(row);
        if (page->focused)
            apply(*page->focused);
        return page;
    }

    std::optional<PendingRequestDescriptor> ShellWidget::Impl::pendingRequest(const nodegraph::NodeRef& target) {
        bool busy = false;
        auto request = uiAdapter.pendingRequest(target, &busy);
        if (!request) {
            showNotice(busy ? QStringLiteral("Request state is busy; no response was sent.")
                            : QStringLiteral("The pending request is no longer actionable."));
            return std::nullopt;
        }
        applyLocalPending(*request);
        return request;
    }

    void ShellWidget::Impl::render(const ui::PendingRequestsSummary* projectedRequests) {
        ShellChromeValues values;
        std::string observationPreview;
        values.title = "Select a thread";
        values.workspace = "No workspace";

        {
            auto read = session.nodeGraph().tryRead();
            if (!read) {
                pendingChrome = true;
                schedulePaneCommit();
                return;
            }
            if (const nodegraph::NodeRef connection = read->find({nodegraph::NodeKind::Connection, "connection"})) {
                const auto state = read->state(connection);
                const std::string transport = exactStringFromValue(valueMember(*state, "transportState"));
                values.connected = state->status == nodegraph::NodeStatus::Connected;
                values.retrying = transport == "retrying" || transport == "connecting";
                values.role = exactStringFromValue(valueMember(*state, "role"));
                values.providerState = exactStringFromValue(valueMember(*state, "providerState"));
                values.canControl = ui::NodeGraphUiAdapter::canControlRequests(*read);
                values.controllerRevision = nodegraph::unsignedIntegerFromValue(valueMember(*state, "controllerRevision")).value_or(0);
                values.providerRevision = nodegraph::unsignedIntegerFromValue(valueMember(*state, "providerAuthorityRevision")).value_or(0);
                if (const auto* report = valueMember(*state, "observations")) {
                    values.observations = jsonFromValue(*report);
                    if (values.canControl && observationDialog) {
                        observationPreview = exactStringFromValue(valueMember(*state, "observationPreview"));
                    }
                }
                if (const nodegraph::Value* settings = valueMember(*state, "settings")) {
                    if (const auto* object = settings->asObject()) {
                        const std::string selected = exactStringFromValue(valueMember(*object, "selected"));
                        const nodegraph::Value* available = valueMember(*object, "available");
                        if (available && available->asArray()) {
                            for (const nodegraph::Value& entry : *available->asArray()) {
                                const auto* transportEntry = entry.asObject();
                                if (transportEntry && exactStringFromValue(valueMember(*transportEntry, "key")) == selected) {
                                    values.selectedTransport = exactStringFromValue(valueMember(*transportEntry, "label"));
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            nodegraph::NodeRef selected = boundGraphThread;
            if (selected && !read->live(selected))
                selected.reset();
            values.tokenUsage = uiAdapter.tokenUsage(selected, *read);
            if (selected) {
                const auto state = read->state(selected);
                values.title = exactStringFromValue(valueMember(*state, "name"));
                if (values.title.empty())
                    values.title = exactStringFromValue(valueMember(*state, "title"));
                if (values.title.empty())
                    values.title = "Untitled thread";
                values.workspace = exactStringFromValue(valueMember(*state, "cwd"));
                values.workspaceChangeUnavailable =
                    nodegraph::threadContextChangeUnavailable(*read, selected, nodegraph::NodeActionKind::ChangeWorkspace);
                values.status = statusFromState(*state);
                values.recoveryOnly = boolFromValue(valueMember(*state, "recoveryOnly"));
                const std::string hydrationState = exactStringFromValue(valueMember(*state, "hydrationState"));
                const bool local = boolFromValue(valueMember(*state, "local"));
                values.conversationReadyForDisplay = hydrationState == "ready" || local || values.recoveryOnly;
                values.hydrationFailed = hydrationState == "failed";
                values.threadAdmissionReady = !values.recoveryOnly &&
                                              (exactStringFromValue(valueMember(*state, "subscriptionPhase")).empty() ||
                                               exactStringFromValue(valueMember(*state, "subscriptionPhase")) == "paused") &&
                                              hydrationState != "loading" && hydrationState != "failed" &&
                                              (state->status != nodegraph::NodeStatus::NotLoaded || hydrationState == "ready");
                for (const auto& operation : read->related(selected, nodegraph::RelationKind::PendingOperation)) {
                    if (exactStringFromValue(valueMember(*read->state(operation), "method")) == "thread/revert") {
                        values.threadAdmissionReady = false;
                    }
                }
                values.lastActivityAt = signedIntegerFromValue(valueMember(*state, "lastActivityAt"));
                for (const std::string_view field : {std::string_view("recencyAt"),
                                                     std::string_view("updatedAt"),
                                                     std::string_view("localActivityAt"),
                                                     std::string_view("localPromptActivityAt")}) {
                    const std::optional<std::int64_t> timestamp = signedIntegerFromValue(valueMember(*state, field));
                    if (timestamp && (!values.lastActivityAt || *timestamp > *values.lastActivityAt))
                        values.lastActivityAt = timestamp;
                }
                nodegraph::NodeRef turn = read->relatedAt(selected, nodegraph::RelationKind::ActiveTurn, 0);
                values.activeTurn = turn && turn->id().kind == nodegraph::NodeKind::Turn;
            } else if (newThreadDraft) {
                values.title = newThreadDraft->name.trimmed().isEmpty() ? "New thread" : utf8(newThreadDraft->name.trimmed());
                values.workspace = utf8(newThreadDraft->workspace);
            }
        }

        std::optional<ui::PendingRequestsSummary> ownedRequests;
        if (!projectedRequests) {
            ownedRequests = pendingRequestSummary();
            if (!ownedRequests) {
                pendingChrome = true;
                schedulePaneCommit();
                return;
            }
            projectedRequests = &*ownedRequests;
        }
        values.totalPending = projectedRequests->total;
        if (reviewSubmit) {
            const auto request = std::ranges::find(projectedRequests->candidates, reviewedRequest, &PendingRequestDescriptor::target);
            const bool live = request != projectedRequests->candidates.end();
            reviewSubmit->setEnabled(live && request->availability == PendingRequestAvailability::Actionable);
            reviewSubmit->setToolTip(live ? text(PendingRequestPolicy::status(*request)) : QStringLiteral("This request has ended."));
            if (!live || request->availability == PendingRequestAvailability::RecoveryOnly) {
                if (auto* dialog = qobject_cast<QDialog*>(reviewSubmit->window())) {
                    dialog->reject();
                }
            }
        }
        const std::optional<std::size_t> attention = PendingRequestPolicy::attentionIndex(
            projectedRequests->candidates, boundGraphThread ? std::string_view(boundGraphThread->id().canonical) : std::string_view{});
        if (attention && *attention < projectedRequests->candidates.size())
            values.attention = projectedRequests->candidates[*attention];
        values.threadPresentation = {boundGraphThread ? boundGraphThread->incarnation() : 0,
                                     middleRegion->conversation().presentedThreadId()};

        const std::string draftIdentity = newThreadDraft || !creationDraftCorrelation.empty()
                                              ? ui::threadPresentationKey(DraftThreadId, creationDraftCorrelation)
                                              : std::string{};
        auto settingsContext =
            uiAdapter.turnSettings(boundGraphThread, draftIdentity, newThreadDraft ? utf8(newThreadDraft->workspace) : std::string{});
        if (!settingsContext) {
            pendingChrome = true;
            schedulePaneCommit();
            return;
        }
        middleRegion->composer().setTurnSettingsContext(std::move(*settingsContext));

        if (values.canControl && (!renderedChrome || !renderedChrome->canControl) && newThreadDraft) {
            readThreadDefaults();
        }
        if (values.canControl && renderedChrome && !renderedChrome->canControl && boundGraphThread && !values.recoveryOnly) {
            hydrateSelectedThreadIfNeeded(boundGraphThread);
        }
        if (observationDialog) {
            observationDialog->present(values.observations, values.canControl, text(observationPreview));
        }
        const bool chromeChanged = !renderedChrome || *renderedChrome != values;
        if (!chromeChanged)
            return;

        if (!boundGraphThread || values.threadPresentation.second.empty() ||
            boundGraphThread->id().canonical == values.threadPresentation.second || values.hydrationFailed) {
            middleRegion->conversation().setEmptyMessage(
                values.recoveryOnly                          ? QStringLiteral("This thread preserves an unsent prompt. Restore it from "
                                                                              "the failed prompt card before continuing.")
                : boundGraphThread && values.hydrationFailed ? QStringLiteral("Thread loading failed. Select Reload to retry.")
                : boundGraphThread && !values.conversationReadyForDisplay ? QStringLiteral("Loading conversation…")
                : boundGraphThread                                        ? QStringLiteral("Conversation activity appears here.")
                                   : (newThreadDraft ? QStringLiteral("Send a message to create this thread.")
                                                     : QStringLiteral("Conversation activity appears here.")));
            if (boundGraphThread) {
                const QString activity = values.lastActivityAt ? lastActivityText(*values.lastActivityAt) : QString{};
                const QString status = text(displayStatus(values.status));
                const std::string_view statusToneValue = statusTone(values.status);
                const QString tone = QString::fromLatin1(statusToneValue.data(), statusToneValue.size());
                middleRegion->setThreadHeading(text(values.title), values.tokenUsage.thread, activity, status, tone);
                middleRegion->setThreadWorkspace(
                    text(values.workspace), text(values.workspaceChangeUnavailable), [this, target = boundGraphThread] {
                        changeWorkspaceDialog(target);
                    });
            } else {
                middleRegion->setThreadHeading(text(values.title), values.tokenUsage.thread);
                middleRegion->setThreadWorkspace(
                    text(values.workspace), QStringLiteral("Create a thread before changing its workspace."), {});
            }
        }
        renderStatus(values);
        overallTokens->setUsage(text(values.tokenUsage.overall.summary), text(values.tokenUsage.overall.details));
        renderedChrome = values;
        ++shellRenderCommits;
        owner->setProperty("shellRenderCommits", static_cast<qulonglong>(shellRenderCommits));
    }

    void ShellWidget::Impl::renderStatus(const ShellChromeValues& status) {
        const QString connectionText = status.selectedTransport.empty() ? QStringLiteral("Connection") : text(status.selectedTransport);
        if (connectionButton->text() != connectionText)
            connectionButton->setText(connectionText);
        const QString connectionTip = status.retrying    ? QStringLiteral("Disconnected, retrying")
                                      : status.connected ? QStringLiteral("Connected bridge transport")
                                                         : QStringLiteral("Disconnected bridge transport");
        if (connectionButton->toolTip() != connectionTip)
            connectionButton->setToolTip(connectionTip);
        connectAction->setEnabled(!status.connected);
        disconnectAction->setEnabled(status.connected);
        reconnectAction->setEnabled(status.connected);
        const QString controllerText = status.role == "controller" ? QStringLiteral("Release control") : QStringLiteral("Claim control");
        if (controllerButton->text() != controllerText)
            controllerButton->setText(controllerText);
        controllerButton->setEnabled(status.connected);

        const QString requestText = QStringLiteral("Requests (%1)").arg(static_cast<qulonglong>(status.totalPending));
        if (requestButton->text() != requestText)
            requestButton->setText(requestText);
        requestButton->setVisible(status.totalPending != 0);
        PendingRequestControls controls;
        if (status.attention) {
            const PendingRequestDescriptor& request = *status.attention;
            const bool replacesTarget =
                !renderedChrome || !renderedChrome->attention || renderedChrome->attention->target != request.target;
            controls = PendingRequestPolicy::controls(request);
            QString requestDetail = text(PendingRequestPolicy::detail(request));
            const QString requestStatus = text(PendingRequestPolicy::status(request));
            if (!requestStatus.isEmpty())
                requestDetail += QStringLiteral("  |  ") + requestStatus;
            middleRegion->composer().setAttentionRequest(text(PendingRequestPolicy::title(request.kind)),
                                                         std::move(requestDetail),
                                                         controls.positive.has_value(),
                                                         controls.positive ? text(controls.positive->label) : QString{},
                                                         controls.negative.has_value(),
                                                         controls.negative ? text(controls.negative->label) : QString{},
                                                         replacesTarget);
        }
        middleRegion->composer().setAttentionVisible(status.attention.has_value());
        middleRegion->composer().setAttentionActionEnabled(
            controls.directEnabled && controls.positive, controls.directEnabled && controls.negative, controls.reviewEnabled);

        QString globalStatus = QStringLiteral("Ready");
        QString globalTone = QStringLiteral("success");
        if (status.retrying) {
            globalStatus = QStringLiteral("Reconnecting");
            globalTone = QStringLiteral("warning");
        } else if (!status.connected) {
            globalStatus = QStringLiteral("Offline");
            globalTone = QStringLiteral("danger");
        } else if (status.providerState != "ready") {
            globalStatus = status.providerState.empty() ? QStringLiteral("Waiting for provider") : QStringLiteral("Provider unavailable");
            globalTone = status.providerState.empty() ? QStringLiteral("warning") : QStringLiteral("danger");
        } else if (status.totalPending != 0) {
            globalStatus = QStringLiteral("Attention required");
            globalTone = QStringLiteral("warning");
        }
        const auto phase = status.observations.value("state", "disabled");
        if (phase != "disabled" && globalStatus == QStringLiteral("Ready")) {
            globalStatus = QStringLiteral("MQTT · ") + text(phase);
            if (phase == "suspended") {
                globalTone = QStringLiteral("warning");
            }
        }
        setStatusTone(globalStatusDot, globalTone, globalStatusLabel);
        setStatusLabelText(globalStatusLabel, globalStatus);
        globalStatusLabel->setToolTip(connectionText + QStringLiteral(": ") + connectionTip);
        globalStatusDot->setToolTip(globalStatusLabel->toolTip());

        middleRegion->composer().setActiveTurn(status.activeTurn);
        middleRegion->composer().setCanSubmit(status.canControl && (boundGraphThread || newThreadDraft) &&
                                              (status.activeTurn || status.threadAdmissionReady));
        middleRegion->composer().setSettingsEnabled(status.canControl && status.threadAdmissionReady &&
                                                    (boundGraphThread || newThreadDraft) && !status.activeTurn);
    }

    std::optional<ui::ThreadListSnapshot> ShellWidget::Impl::threadSnapshot(std::uint64_t* revision) {
        const auto draft = middleRegion->threads().optimisticThread();
        return uiAdapter.threads(boundGraphThread, revision, &middleRegion->threads().browserOptions(), draft ? &*draft : nullptr);
    }

    void ShellWidget::Impl::readThreadDefaults() {
        if (newThreadDraft && !newThreadDraft->workspace.isEmpty()) {
            nodegraph::RuntimeAction action{
                nodegraph::RuntimeActionKind::ReadThreadDefaults, {{"cwd", utf8(newThreadDraft->workspace)}}, {}, {}, {}};
            static_cast<void>(session.sendRuntimeAction(action));
        }
    }

    void ShellWidget::Impl::beginThreadDraft(NewThreadDraft draft) {
        newThreadDraft = draft;
        readThreadDefaults();
        creationDraftCorrelation = "qt-draft:" + std::to_string(nextCreationDraftSerial++);
        selectedGraphThreadId.clear();
        bindGraphPanes({});
        ui::ThreadListRow row;
        row.id = DraftThreadId;
        row.presentationKey = ui::threadPresentationKey(DraftThreadId, creationDraftCorrelation);
        row.title = draft.name.isEmpty() ? "New thread" : utf8(draft.name);
        row.cwd = utf8(draft.workspace);
        row.projectId = draft.projectId;
        row.sectionId = draft.sectionId;
        middleRegion->threads().beginOptimisticThread(row);
        if (auto threads = threadSnapshot())
            middleRegion->threads().refresh(*threads);
    }

    QStringList ShellWidget::Impl::projectWorkspaceRoots(const std::string& project) {
        QStringList choices;
        if (!project.empty()) {
            if (const auto snapshot = threadSnapshot()) {
                const auto found = std::ranges::find(snapshot->projects, project, &ui::ThreadGroup::id);
                if (found != snapshot->projects.end()) {
                    for (const auto& root : found->fields.value("roots", nlohmann::json::array())) {
                        if (root.is_object() && root.contains("path") && root["path"].is_string()) {
                            choices.push_back(text(root["path"].get<std::string>()));
                        }
                    }
                }
            }
        }
        return choices;
    }

    void ShellWidget::Impl::changeWorkspaceDialog(const nodegraph::NodeRef& thread) {
        const auto row = uiAdapter.threadRow(thread);
        if (!row || !row->workspaceChangeUnavailable.empty()) {
            showNotice(row ? text(row->workspaceChangeUnavailable) : QStringLiteral("Thread state is unavailable."));
        } else {
            FileSelectionDialog dialog(
                text(row->cwd), owner, text(row->title), projectWorkspaceRoots(row->projectId), session.filesystemAccess());
            if (dialog.exec() == QDialog::Accepted && dialog.selectedDirectory() != text(row->cwd)) {
                nodegraph::NodeAction action{
                    thread, nodegraph::NodeActionKind::ChangeWorkspace, {}, {}, {{"cwd", utf8(dialog.selectedDirectory())}}, {}};
                static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Workspace change was not admitted; try again.")));
            }
        }
    }

    void ShellWidget::Impl::resumeThreadDialog(const nodegraph::NodeRef& thread, bool changeInstructions) {
        const auto row = uiAdapter.threadRow(thread);
        if (!row || !row->subscriptionUnavailable.empty()) {
            showNotice(row ? text(row->subscriptionUnavailable) : QStringLiteral("Thread state is unavailable."));
        } else {
            NewThreadDraft initial;
            initial.workspace = text(row->cwd);
            if (auto read = session.nodeGraph().tryRead(); read && read->live(thread)) {
                const auto* retained = valueMember(*read->state(thread), "resumeOptions");
                if (retained && retained->asObject()) {
                    if (const auto* value = valueMember(*retained->asObject(), "cwd"); value && value->asString()) {
                        initial.workspace = text(*value->asString());
                    }
                    if (const auto* value = valueMember(*retained->asObject(), "baseInstructions"); value && value->asString()) {
                        initial.resumeBaseInstructions = text(*value->asString());
                    }
                    if (const auto* value = valueMember(*retained->asObject(), "developerInstructions"); value && value->asString()) {
                        initial.resumeDeveloperInstructions = text(*value->asString());
                    }
                }
            }
            NewThreadDialog dialog(initial,
                                   changeInstructions ? NewThreadDialog::Purpose::ChangeInstructions : NewThreadDialog::Purpose::Resume,
                                   owner,
                                   projectWorkspaceRoots(row->projectId),
                                   [this] {
                                       return session.filesystemAccess();
                                   });
            if (dialog.exec() == QDialog::Accepted) {
                const auto draft = dialog.draft();
                nodegraph::NodeAction action{thread,
                                             changeInstructions ? nodegraph::NodeActionKind::ChangeDeveloperInstructions
                                                                : nodegraph::NodeActionKind::Resume,
                                             {},
                                             {},
                                             {},
                                             {}};
                if (draft.workspace != text(row->cwd)) {
                    action.payload.emplace("cwd", utf8(draft.workspace));
                }
                if (draft.resumeBaseInstructions) {
                    action.payload.emplace("baseInstructions", utf8(*draft.resumeBaseInstructions));
                }
                if (draft.resumeDeveloperInstructions) {
                    action.payload.emplace("developerInstructions", utf8(*draft.resumeDeveloperInstructions));
                }
                static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Resume options were not admitted.")));
            }
        }
    }

    void ShellWidget::Impl::beginNewThreadDialog(std::string project, std::string section) {
        if (!creationDraftCorrelation.empty()) {
            showNotice(QStringLiteral("A new-thread draft is already active. Select another thread to abandon it before starting another."),
                       false);
        } else {
            const auto choices = projectWorkspaceRoots(project);
            NewThreadDraft initial;
            initial.workspace = choices.size() == 1 ? choices.front() : QString{};
            NewThreadDialog dialog(initial, NewThreadDialog::Purpose::Create, owner, choices, [this] {
                return session.filesystemAccess();
            });
            if (dialog.exec() == QDialog::Accepted) {
                NewThreadDraft draft = dialog.draft();
                draft.projectId = std::move(project);
                draft.sectionId = std::move(section);
                beginThreadDraft(std::move(draft));
                middleRegion->composer().promptEditor()->setFocus();
            }
        }
    }

    std::optional<NewThreadDraft> ShellWidget::Impl::suggestedForkDraft(const nodegraph::NodeRef& thread) const {
        if (!thread || thread->id().kind != nodegraph::NodeKind::Thread)
            return std::nullopt;
        const std::optional<ui::ThreadListRow> source = uiAdapter.threadRow(thread);
        if (!source)
            return std::nullopt;
        const std::optional<ui::ThreadListSnapshot> snapshot = uiAdapter.threads({});
        if (!snapshot)
            return std::nullopt;

        std::vector<std::string> titles;
        collectThreadTitles(snapshot->roots, titles);
        NewThreadDraft draft;
        draft.workspace = text(source->cwd);
        draft.name = text(suggestForkName(source->title, titles));

        if (auto read = session.nodeGraph().tryRead(); read && read->live(thread)) {
            const std::shared_ptr<const nodegraph::NodeState> state = read->state(thread);
            draft.baseInstructions = text(exactStringFromValue(valueMember(*state, "baseInstructions")));
            draft.developerInstructions = text(exactStringFromValue(valueMember(*state, "developerInstructions")));
            draft.ephemeral = boolFromValue(valueMember(*state, "ephemeral"));
        }
        return draft;
    }

    void ShellWidget::Impl::forkThread(const nodegraph::NodeRef& thread,
                                       NewThreadDraft draft,
                                       bool includeOptions,
                                       const nodegraph::NodeRef& turn) {
        if (!thread || thread->id().kind != nodegraph::NodeKind::Thread || !uiAdapter.threadRow(thread)) {
            showNotice(QStringLiteral("The source thread is no longer available; no fork was sent."));
        } else {
            nodegraph::NodeAction action{thread, nodegraph::NodeActionKind::Fork, {}, {}, {}, {}};
            if (turn) {
                auto read = session.nodeGraph().tryRead();
                if (!read || !read->live(turn) || read->parent(turn) != thread) {
                    showNotice(QStringLiteral("The selected turn is no longer available; no fork was sent."));
                } else {
                    action.payload.emplace("lastTurnId", nodegraph::protocolCanonicalId(*read->state(turn), turn));
                }
            }
            const QString requestedName = draft.name.trimmed();
            if (!draft.ephemeral && !requestedName.isEmpty()) {
                action.payload.emplace("requestedName", utf8(requestedName));
            }
            if (includeOptions) {
                const QString workspace = draft.workspace.trimmed();
                if (!workspace.isEmpty()) {
                    action.payload.emplace("cwd", utf8(workspace));
                }
                const QString baseInstructions = draft.baseInstructions.trimmed();
                if (!baseInstructions.isEmpty()) {
                    action.payload.emplace("baseInstructions", utf8(baseInstructions));
                }
                const QString developerInstructions = draft.developerInstructions.trimmed();
                if (!developerInstructions.isEmpty()) {
                    action.payload.emplace("developerInstructions", utf8(developerInstructions));
                }
                action.payload.emplace("ephemeral", draft.ephemeral);
            }
            if (!turn || action.payload.contains("lastTurnId")) {
                static_cast<void>(sendNodeAction(std::move(action), QStringLiteral("Thread fork was not admitted; try again.")));
            }
        }
    }

    void ShellWidget::Impl::beginForkThreadDialog(nodegraph::NodeRef thread, nodegraph::NodeRef turn) {
        const auto draft = suggestedForkDraft(thread);
        if (!draft) {
            showNotice(QStringLiteral("Thread state is busy; try Fork with options again."));
        } else {
            const auto row = uiAdapter.threadRow(thread);
            NewThreadDialog dialog(
                *draft, NewThreadDialog::Purpose::Fork, owner, projectWorkspaceRoots(row ? row->projectId : std::string{}), [this] {
                    return session.filesystemAccess();
                });
            if (dialog.exec() == QDialog::Accepted) {
                auto selected = dialog.draft();
                if (selected.name.trimmed().isEmpty()) {
                    selected.name = draft->name;
                }
                forkThread(thread, std::move(selected), true, turn);
            }
        }
    }

    void ShellWidget::Impl::renameThreadDialog(const nodegraph::NodeRef& thread) {
        if (!thread || thread->id().kind != nodegraph::NodeKind::Thread)
            return;
        std::string currentName;
        if (auto read = session.nodeGraph().tryRead()) {
            if (!read->live(thread))
                return;
            const auto state = read->state(thread);
            currentName = exactStringFromValue(valueMember(*state, "name"));
            if (currentName.empty())
                currentName = exactStringFromValue(valueMember(*state, "title"));
        } else {
            showNotice(QStringLiteral("Thread state is busy; try again."));
            return;
        }
        const auto retained = retainedRenames.find(thread.get());
        const QString initialName = retained == retainedRenames.end() ? text(currentName) : retained->second.second;
        bool accepted = false;
        const QString name =
            QInputDialog::getText(owner, QStringLiteral("Rename thread"), QStringLiteral("Name"), QLineEdit::Normal, initialName, &accepted)
                .trimmed();
        if (!accepted || name.isEmpty())
            return;
        {
            auto read = session.nodeGraph().tryRead();
            if (!read) {
                showNotice(QStringLiteral("Thread state is busy; the rename was not sent."));
                return;
            }
            if (!read->live(thread)) {
                retainedRenames.erase(thread.get());
                showNotice(QStringLiteral("The thread was removed while Rename was open; no rename was sent."));
                return;
            }
        }
        nodegraph::NodeAction action{thread, nodegraph::NodeActionKind::Rename, {}, {}, {}, {}};
        action.payload.emplace("name", utf8(name));
        const nodegraph::ChannelSendStatus status = session.sendNodeAction(action);
        if (!nodegraph::deliveryGuaranteed(status)) {
            retainedRenames.insert_or_assign(thread.get(), std::pair{thread, name});
            showNotice(QStringLiteral("Rename request was not admitted. Reopen Rename to recover the "
                                      "name you entered."));
            return;
        }
        retainedRenames.erase(thread.get());
        if (nodegraph::wakeFailed(status))
            showNotice(QStringLiteral("The rename was admitted after a worker wake-up failure; bounded "
                                      "fallback delivery is active."));
    }

    void ShellWidget::Impl::showTurnMenu(nodegraph::NodeRef item, QPoint position) {
        nodegraph::NodeRef turn, thread;
        std::string reason = "Conversation state is busy; try again.";
        if (auto read = session.nodeGraph().tryRead()) {
            if (item && read->live(item)) {
                turn = read->parent(item);
                thread = turn ? read->parent(turn) : nodegraph::NodeRef{};
            }
            reason = nodegraph::threadRevertUnavailable(*read, turn);
        }
        QMenu menu(owner);
        menu.setToolTipsVisible(true);
        auto* quick = menu.addAction(QStringLiteral("Quick fork from here"));
        auto* options = menu.addAction(QStringLiteral("Fork from here with options…"));
        for (auto* action : {quick, options}) {
            action->setEnabled(thread && renderedChrome && renderedChrome->canControl);
        }
        menu.addSeparator();
        QAction* remove = menu.addAction(QStringLiteral("Remove this turn and all later turns…"));
        remove->setEnabled(reason.empty());
        remove->setToolTip(text(reason));
        const auto* selected = menu.exec(position);
        if (selected == options) {
            beginForkThreadDialog(thread, turn);
        } else if (selected == quick) {
            const auto draft = suggestedForkDraft(thread);
            if (draft) {
                forkThread(thread, *draft, false, turn);
            } else {
                showNotice(QStringLiteral("Thread state is busy; try Quick fork again."));
            }
        } else if (selected == remove && reason.empty()) {
            QMessageBox confirmation(
                QMessageBox::Warning,
                QStringLiteral("Remove conversation history?"),
                QStringLiteral(
                    "This will permanently remove the selected turn and every later turn from this conversation. Earlier turns will "
                    "remain. File changes and commands already performed will not be undone."),
                QMessageBox::NoButton,
                owner);
            auto* cancel = confirmation.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
            auto* accepted = confirmation.addButton(QStringLiteral("Remove turns"), QMessageBox::DestructiveRole);
            confirmation.setDefaultButton(cancel);
            confirmation.setEscapeButton(cancel);
            confirmation.exec();
            if (confirmation.clickedButton() == accepted) {
                reason = "Conversation state is busy; try again.";
                if (auto read = session.nodeGraph().tryRead()) {
                    reason = nodegraph::threadRevertUnavailable(*read, turn);
                }
                if (reason.empty()) {
                    static_cast<void>(sendNodeAction({turn, nodegraph::NodeActionKind::RevertTurn, {}, {}, {}, {}},
                                                     QStringLiteral("History removal was not admitted; try again.")));
                } else {
                    showNotice(text(reason));
                }
            }
        }
    }

    void ShellWidget::Impl::confirmDeleteThread(const nodegraph::NodeRef& thread) {
        if (!thread || thread->id().kind != nodegraph::NodeKind::Thread)
            return;
        if (QMessageBox::question(owner,
                                  QStringLiteral("Delete thread"),
                                  QStringLiteral("Delete the selected thread?"),
                                  QMessageBox::Yes | QMessageBox::Cancel,
                                  QMessageBox::Cancel) != QMessageBox::Yes)
            return;
        if (!uiAdapter.threadRow(thread)) {
            showNotice(QStringLiteral("The thread is no longer available; no delete was sent."));
            return;
        }
        static_cast<void>(sendNodeAction({thread, nodegraph::NodeActionKind::Delete, {}, {}, {}, {}},
                                         QStringLiteral("Delete request was not admitted; try again.")));
    }

    bool ShellWidget::Impl::submitPrompt(QString prompt, std::vector<AttachmentDraft> attachments) {
        if (prompt.trimmed().isEmpty() && attachments.empty())
            return false;
        TurnSettingsPolicy& settings = middleRegion->composer().turnSettings();
        std::vector<nodegraph::Attachment> ownedAttachments;
        ownedAttachments.reserve(attachments.size());
        for (AttachmentDraft& attachment : attachments) {
            ownedAttachments.push_back(
                {std::move(attachment.path), std::move(attachment.name), std::move(attachment.mimeType), std::nullopt});
        }

        bool admitted = false;
        const std::optional<middle::ThreadPane::VisibleThread> visible = middleRegion->threads().visiblySelectedThread();
        nodegraph::NodeRef target = visible && visible->target == boundGraphThread ? visible->target : nodegraph::NodeRef{};
        const bool visibleDraft = visible && !visible->target && visible->id == DraftThreadId &&
                                  visible->presentationKey == ui::threadPresentationKey(DraftThreadId, creationDraftCorrelation);
        if (target) {
            QString graphRejection;
            if (auto read = session.nodeGraph().tryRead()) {
                if (!read->live(target)) {
                    graphRejection = QStringLiteral("The selected thread is no longer available. Your "
                                                    "message was not sent.");
                } else {
                    const auto state = read->state(target);
                    const std::string hydration = exactStringFromValue(valueMember(*state, "hydrationState"));
                    const nodegraph::NodeRef turn = read->relatedAt(target, nodegraph::RelationKind::ActiveTurn, 0);
                    const bool steeringKnownActiveTurn = turn && turn->id().kind == nodegraph::NodeKind::Turn;
                    if (!steeringKnownActiveTurn && (hydration == "loading" || hydration == "failed" ||
                                                     (state->status == nodegraph::NodeStatus::NotLoaded && hydration != "ready"))) {
                        const std::string detail = exactStringFromValue(valueMember(*state, "hydrationError"));
                        graphRejection = text(detail.empty() ? "This thread must finish loading before sending. Your "
                                                               "draft is still available."
                                                             : detail + ". Reload the thread; your draft is still available.");
                    }
                }
            } else {
                graphRejection = QStringLiteral("Thread state is busy. Your draft is still available; try again.");
            }
            // The graph read guard above is gone before any QWidget is touched.
            if (!graphRejection.isEmpty()) {
                showNotice(std::move(graphRejection));
                return false;
            }
            auto settingsContext = uiAdapter.turnSettings(target);
            if (!settingsContext) {
                showNotice(QStringLiteral("Thread settings are busy. Your message was not sent; try again."));
                return false;
            }
            middleRegion->composer().setTurnSettingsContext(std::move(*settingsContext));
            nodegraph::NodeAction action{target, nodegraph::NodeActionKind::SubmitPrompt, {}, {}, {}, {}};
            action.promptText = utf8(prompt);
            action.attachments = std::move(ownedAttachments);
            action.payload = objectFromJson(settings.startOptions(TurnSettingsScope::Turn));
            admitted = sendNodeAction(std::move(action), QStringLiteral("Your message was not sent; the worker queue is full."));
        } else if (visibleDraft && newThreadDraft) {
            auto settingsContext = uiAdapter.turnSettings({}, ui::threadPresentationKey(DraftThreadId, creationDraftCorrelation));
            if (!settingsContext) {
                showNotice(QStringLiteral("Thread settings are busy. Your message was not sent; try again."));
                return false;
            }
            middleRegion->composer().setTurnSettingsContext(std::move(*settingsContext));
            nodegraph::RuntimeAction action;
            action.kind = nodegraph::RuntimeActionKind::CreateThread;
            action.correlation = creationDraftCorrelation;
            action.promptText = utf8(prompt);
            action.attachments = std::move(ownedAttachments);
            nodegraph::Value::Object threadStart = objectFromJson(settings.startOptions(TurnSettingsScope::Thread));
            threadStart.insert_or_assign("cwd", utf8(newThreadDraft->workspace));
            if (!newThreadDraft->projectId.empty())
                threadStart.insert_or_assign("projectId", newThreadDraft->projectId);
            if (!newThreadDraft->sectionId.empty())
                action.payload.insert_or_assign("sectionId", newThreadDraft->sectionId);
            if (!newThreadDraft->ephemeral && !newThreadDraft->name.trimmed().isEmpty())
                action.payload.insert_or_assign("requestedName", utf8(newThreadDraft->name));
            if (!newThreadDraft->baseInstructions.isEmpty())
                threadStart.insert_or_assign("baseInstructions", utf8(newThreadDraft->baseInstructions));
            if (!newThreadDraft->developerInstructions.isEmpty())
                threadStart.insert_or_assign("developerInstructions", utf8(newThreadDraft->developerInstructions));
            if (newThreadDraft->ephemeral)
                threadStart.insert_or_assign("ephemeral", true);
            action.payload.insert_or_assign("threadStart", nodegraph::Value(std::move(threadStart)));
            action.payload.insert_or_assign("turnStart", nodegraph::Value(objectFromJson(settings.startOptions(TurnSettingsScope::Turn))));
            admitted = sendRuntimeAction(std::move(action), QStringLiteral("Your message was not sent; the worker queue is full."));
            if (admitted)
                newThreadDraft.reset();
        } else {
            showNotice(QStringLiteral("No destination thread is selected. Your message was not sent."));
        }
        return admitted;
    }

    void ShellWidget::Impl::recoverPrompt(const nodegraph::NodeRef& prompt) {
        if (!prompt || prompt->id().kind != nodegraph::NodeKind::Item)
            return;

        std::shared_ptr<const nodegraph::NodeState> state;
        if (auto read = session.nodeGraph().tryRead()) {
            if (!read->live(prompt))
                return;
            state = read->state(prompt);
            if (!boolFromValue(valueMember(*state, "requiresExplicitRecovery")))
                return;
        } else {
            showNotice(QStringLiteral("Prompt state is busy; the preserved prompt was not changed."));
            return;
        }
        std::string authoredText = exactStringFromValue(valueMember(*state, "authoredText"));
        if (authoredText.empty())
            authoredText = exactStringFromValue(valueMember(*state, "text"));
        std::vector<AttachmentDraft> attachments = graphAttachmentDrafts(*state);

        if (!middleRegion->composer().promptEditor()->toPlainText().isEmpty() || !middleRegion->composer().attachments().empty()) {
            showNotice(QStringLiteral("Clear or send the current draft before restoring this prompt. The "
                                      "preserved prompt was not changed."));
            return;
        }

        NewThreadDraft draft;
        const nodegraph::Value::Object* threadStart = nullptr;
        if (const nodegraph::Value* value = valueMember(*state, "threadStartOptions"))
            threadStart = value->asObject();
        const std::string recoveredWorkspace = threadStart ? exactStringFromValue(valueMember(*threadStart, "cwd")) : std::string{};
        draft.workspace = text(recoveredWorkspace);
        const std::string requestedName = exactStringFromValue(valueMember(*state, "requestedName"));
        draft.name = requestedName.empty() ? QStringLiteral("Recovered prompt") : text(requestedName);
        draft.sectionId = exactStringFromValue(valueMember(*state, "sectionId"));
        if (threadStart) {
            draft.projectId = exactStringFromValue(valueMember(*threadStart, "projectId"));
            draft.baseInstructions = text(exactStringFromValue(valueMember(*threadStart, "baseInstructions")));
            draft.developerInstructions = text(exactStringFromValue(valueMember(*threadStart, "developerInstructions")));
            draft.ephemeral = boolFromValue(valueMember(*threadStart, "ephemeral"));
        }
        beginThreadDraft(std::move(draft));
        middleRegion->composer().promptEditor()->setPlainText(text(authoredText));
        middleRegion->composer().setAttachments(std::move(attachments));
        middleRegion->composer().promptEditor()->setFocus();
        showNotice(QStringLiteral("The unsent prompt was restored to a new-thread draft."), false);
    }

    void ShellWidget::Impl::respondToRenderedPending(void (Impl::*respond)(const nodegraph::NodeRef&)) {
        if (!renderedChrome || !renderedChrome->attention) {
            showNotice(QStringLiteral("The pending request is no longer actionable."));
            return;
        }
        (this->*respond)(renderedChrome->attention->target);
    }

    bool ShellWidget::Impl::submitPending(const PendingRequestDescriptor& request, PendingRequestSubmission submission) {
        if (request.availability == PendingRequestAvailability::Submitting) {
            showNotice(QStringLiteral("This request response is already submitting."), false);
            return false;
        }
        if (request.availability != PendingRequestAvailability::Actionable) {
            localPendingRequests.insert_or_assign(request.target, LocalPendingRequest{std::move(submission), std::nullopt});
            pendingChrome = true;
            pendingInspector = true;
            schedulePaneCommit();
            showNotice(request.availability == PendingRequestAvailability::RecoveryOnly
                           ? QStringLiteral("The original request ended when the provider "
                                            "changed. Your authored response remains preserved "
                                            "for review, but was not sent.")
                           : QStringLiteral("Controller access is unavailable. Your response "
                                            "remains preserved for review."));
            return false;
        }

        nodegraph::NodeAction action{request.target, nodegraph::NodeActionKind::ResolveInteraction, {}, {}, {}, {}};
        action.payload.emplace("choice", nodegraph::Value(submission.choice));
        if (!submission.input.is_null())
            action.payload.emplace("input", valueFromJson(submission.input));
        if (!submission.metadata.is_null())
            action.payload.emplace("metadata", valueFromJson(submission.metadata));
        auto [local, inserted] =
            localPendingRequests.insert_or_assign(request.target, LocalPendingRequest{std::move(submission), request.responseRevision});
        static_cast<void>(inserted);
        const nodegraph::ChannelSendStatus status = session.sendNodeAction(action);
        if (!nodegraph::deliveryGuaranteed(status)) {
            local->second.awaitingResponseAfter.reset();
            showNotice(QStringLiteral("Your response was not admitted. Reopen Review to recover the input "
                                      "you entered; the request remains pending."));
        } else if (nodegraph::wakeFailed(status)) {
            showNotice(QStringLiteral("The response was admitted after a worker wake-up failure; bounded "
                                      "fallback delivery is active."));
        }
        pendingChrome = true;
        pendingInspector = true;
        schedulePaneCommit();
        return nodegraph::deliveryGuaranteed(status);
    }

    void ShellWidget::Impl::presentPending(PendingRequestDescriptor request) {
        if (request.availability == PendingRequestAvailability::Submitting) {
            showNotice(QStringLiteral("This request response is already submitting."), false);
            return;
        }
        if (request.availability != PendingRequestAvailability::Actionable && !request.retainedSubmission) {
            showNotice(QStringLiteral("Controller access is unavailable; no response was sent."));
            return;
        }
        const auto submission = [&] {
            // Reuse the shell's request projection while this exact dialog is alive.
            const QScopedValueRollback targetScope(reviewedRequest, request.target);
            const QScopedValueRollback submitScope(reviewSubmit);
            return PendingRequestDialog::present(
                request, owner, request.retainedSubmission ? &*request.retainedSubmission : nullptr, [this](QPushButton* button) {
                    reviewSubmit = button;
                    pendingChrome = true;
                    schedulePaneCommit();
                });
        }();
        acknowledgeDetachedTargets();
        if (!submission)
            return;
        const auto current = pendingRequest(request.target);
        if (current)
            static_cast<void>(submitPending(*current, *submission));
    }

    void ShellWidget::Impl::reviewPending(const nodegraph::NodeRef& target) {
        const auto request = pendingRequest(target);
        if (request)
            presentPending(*request);
    }

    void ShellWidget::Impl::acceptPending(const nodegraph::NodeRef& target) {
        const auto request = pendingRequest(target);
        if (!request)
            return;
        if (request->availability != PendingRequestAvailability::Actionable) {
            showNotice(QStringLiteral("Controller access is unavailable; no response was sent."));
            return;
        }
        const auto positive = PendingRequestPolicy::controls(*request).positive;
        if (!positive) {
            presentPending(*request);
            return;
        }
        static_cast<void>(submitPending(*request, PendingRequestSubmission{positive->value, nullptr, nullptr}));
    }

    void ShellWidget::Impl::rejectPending(const nodegraph::NodeRef& target) {
        const auto request = pendingRequest(target);
        if (!request)
            return;
        if (request->availability != PendingRequestAvailability::Actionable) {
            showNotice(QStringLiteral("Controller access is unavailable; no response was sent."));
            return;
        }
        const auto negative = PendingRequestPolicy::controls(*request).negative;
        if (!negative) {
            presentPending(*request);
            return;
        }
        static_cast<void>(submitPending(*request, PendingRequestSubmission{negative->value, nullptr, nullptr}));
    }

    ShellWidget::ShellWidget(FrontendSession& session, QWidget* parent)
        : QWidget(parent)
        , impl(nullptr) {
        // Impl installs this widget as the application event filter. Keep the
        // member in a defined null state while Impl builds child widgets: their
        // construction can synchronously pass events through that filter.
        impl = std::make_unique<Impl>(this, session);
    }

    ShellWidget::~ShellWidget() = default;

    bool ShellWidget::eventFilter(QObject* watched, QEvent* event) {
        if (watched == qApp && event && event->type() == QEvent::ApplicationFontChange) {
            const QString styleSheet = UiStyle::applicationStyleSheet();
            if (qApp->styleSheet() != styleSheet) {
                qApp->setStyleSheet(styleSheet);
            }
        }
        if (impl && event &&
            (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::KeyPress || event->type() == QEvent::Wheel)) {
            impl->acknowledgeConversationInput(watched);
        }
        const bool routed = impl && impl->middleRegion->routeScrollEvent(watched, event);
        return routed || QWidget::eventFilter(watched, event);
    }

} // namespace codexui::codex
