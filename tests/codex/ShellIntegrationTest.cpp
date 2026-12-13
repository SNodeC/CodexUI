// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

// SNode.C declares emit() before Qt defines its emit macro.
// clang-format off
#include <core/SNodeC.h>
#include <utils/Config.h>
// clang-format on

#include "AccessibilityEventProbe.h"
#include "codex/Configuration.h"
#include "codex/FileSelectionDialog.h"
#include "codex/FrontendSession.h"
#include "codex/NewThreadDialog.h"
#include "codex/PendingRequestDialog.h"
#include "codex/ShellWidget.h"
#include "codex/ThreadBrowser.h"
#include "codex/middle/ComposerPane.h"
#include "codex/middle/ConversationCards.h"
#include "codex/middle/ConversationView.h"
#include "codex/middle/InspectorPane.h"
#include "codex/middle/ThreadPane.h"
#include "codex/nodegraph/WorkerLogic.h"
#include "codex/ui/ExpandingPromptEditor.h"
#include "codex/ui/NodeGraphUiAdapter.h"
#include "codex/ui/UiStyle.h"

#include <QAccessible>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFontInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPersistentModelIndex>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProxyStyle>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSplitter>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "codex/AttachmentDraft.h"
#include "codex/PendingRequestPolicy.h"
#include "codex/TurnSettingsPolicy.h"
#include "codex/UiStatus.h"
#include "codex/middle/ConversationItemModel.h"
#include "codex/middle/MiddleTypes.h"
#include "codex/nodegraph/EventFd.h"
#include "codex/nodegraph/Messages.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ProtocolUpdater.h"
#include "codex/nodegraph/ThreadChannels.h"
#include "codex/nodegraph/Value.h"
#include "codex/ui/UiViewState.h"
#include <array>
#include <cmath>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <qabstractbutton.h>
#include <qabstractscrollarea.h>
#include <qabstractslider.h>
#include <qaccessible_base.h>
#include <qbytearrayview.h>
#include <qchar.h>
#include <qcolor.h>
#include <qcontainerfwd.h>
#include <qcoreevent.h>
#include <qfont.h>
#include <qitemselectionmodel.h>
#include <qlist.h>
#include <qmetatype.h>
#include <qminmax.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qpalette.h>
#include <qpixmap.h>
#include <qpoint.h>
#include <qrect.h>
#include <qregion.h>
#include <qsize.h>
#include <qstring.h>
#include <qstringalgorithms.h>
#include <qstringview.h>
#include <qswap.h>
#include <qtabwidget.h>
#include <qtconfigmacros.h>
#include <qtenvironmentvariables.h>
#include <qtextcursor.h>
#include <qtgui-config.h>
#include <qtoolbutton.h>
#include <qtypeinfo.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qwidget.h>
#include <span>
#include <type_traits>

namespace codexui::codex {

// The production API intentionally exposes no graph writer or mailbox
// consumer to Qt. This friend is confined to this integration test and acts
// as the worker side of that boundary without adding a third execution path.
class FrontendSessionTestPeer final {
public:
  static nodegraph::NodeGraph &graph(FrontendSession &session) {
    return session.graph;
  }

  static nodegraph::ThreadChannels &channels(FrontendSession &session) {
    return session.channels;
  }

  static void drainWorkerMessages(FrontendSession &session) {
    session.drainWorkerMessages();
  }

  static void deliverGraphChanged(FrontendSession &session,
                                  const nodegraph::GraphChanged &change) {
    if (session.graphChangedHandler)
      session.graphChangedHandler(change);
  }
};

namespace {

using namespace codexui::nodegraph;

class AnimationDurationStyle final : public QProxyStyle {
public:
  explicit AnimationDurationStyle(int duration) : duration_(duration) {}

  int styleHint(StyleHint hint, const QStyleOption *option = nullptr,
                const QWidget *widget = nullptr,
                QStyleHintReturn *returnData = nullptr) const override {
    return hint == SH_Widget_Animation_Duration
               ? duration_
               : QProxyStyle::styleHint(hint, option, widget, returnData);
  }

private:
  int duration_;
};

class StyleChangeProbe final : public QObject {
public:
  int styleChanges = 0;

protected:
  bool eventFilter(QObject *, QEvent *event) override {
    if (event && event->type() == QEvent::StyleChange)
      ++styleChanges;
    return false;
  }
};

int failures = 0;

void require(bool condition, std::string_view message) {
  if (condition)
    return;
  ++failures;
  std::cerr << "FAILED: " << message << '\n';
}

void spin(int milliseconds = 20) {
  QElapsedTimer timer;
  timer.start();
  do {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QThread::msleep(1);
  } while (timer.elapsed() < std::max(milliseconds, 1));
}

bool spinUntil(const std::function<bool()> &predicate,
               int timeoutMilliseconds = 1000) {
  QElapsedTimer timer;
  timer.start();
  while (!predicate() && timer.elapsed() < timeoutMilliseconds)
    spin(2);
  return predicate();
}

const Value *field(const std::shared_ptr<const NodeState> &state,
                   std::string_view name) {
  if (!state)
    return nullptr;
  const auto found = state->fields.find(name);
  return found == state->fields.end() ? nullptr : &found->second;
}

bool stringFieldEquals(const std::shared_ptr<const NodeState> &state,
                       std::string_view name, std::string_view expected) {
  const Value *value = field(state, name);
  return value && value->asString() && *value->asString() == expected;
}

PendingRequestDescriptor dialogRequest(PendingRequestKind kind,
                                       nlohmann::json raw) {
  PendingRequestDescriptor request;
  request.kind = kind;
  request.threadId = "thread-a";
  request.raw = std::move(raw);
  request.availability = PendingRequestAvailability::Actionable;
  return request;
}

std::vector<QtToWorkerMessage> takeQtMessages(ThreadChannels &channels) {
  static_cast<void>(channels.drainQtToWorkerWake());
  std::vector<QtToWorkerMessage> messages;
  QtToWorkerMessage message;
  while (channels.tryReceiveForWorker(message)) {
    messages.emplace_back(std::move(message));
    message = ShutdownRequest{};
  }
  return messages;
}

void applyThread(WorkerLogic &worker, std::string id,
                 std::string name = "Graph thread") {
  static_cast<void>(worker.apply(DecodedMessage{
      DecodedMessageKind::ServerNotification,
      "thread/started",
      std::nullopt,
      {{"thread", Value(Value::Object{{"id", Value(std::move(id))},
                                      {"name", Value(std::move(name))},
                                      {"cwd", Value("/tmp")}})}}}));
}

void makeReady(WorkerLogic &worker);
bool selectThread(QTreeWidget *list, std::string_view id);
QTreeWidgetItem *threadItem(QTreeWidget *list, std::string_view id, QTreeWidgetItem *parent);

void tokenUsageUpdatesBothShellSurfaces(Configuration &configuration) {
  FrontendSession session(configuration);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session),
                     FrontendSessionTestPeer::channels(session));
  ShellWidget shell(session);
  shell.setStyleSheet(UiStyle::applicationStyleSheet());
  shell.resize(1800, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "usage-a");
  applyThread(worker, "usage-b");
  auto *overall = shell.findChild<QLabel *>(QStringLiteral("overallTokenUsage"));
  auto *thread = shell.findChild<QLabel *>(QStringLiteral("threadTokenUsage"));
  const ProtocolRequestId usageRequest("startup-usage");
  const auto request = worker.applyDetailed({DecodedMessageKind::ClientRequest,
      "account/usage/read", usageRequest, {}});
  static_cast<void>(worker.apply({DecodedMessageKind::ClientResult,
      "account/usage/read", usageRequest,
      {{"summary", Value::Object{{"lifetimeTokens", 9000}}}}, request.primary}));
  require(spinUntil([&] {
    return overall && overall->toolTip().contains("Account lifetime tokens: 9,000");
  }), "startup account response fills the footer before any thread usage arrives");
  const auto publish = [&](const char *id, int total) {
    static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
        "thread/tokenUsage/updated", std::nullopt,
        {{"threadId", id}, {"turnId", "usage-turn"},
         {"tokenUsage", Value::Object{{"total", Value::Object{
             {"totalTokens", total}, {"inputTokens", total - 10}, {"outputTokens", 10}}},
             {"last", Value::Object{{"totalTokens", 50}}}, {"modelContextWindow", 1000}}}}}));
  };
  publish("usage-a", 100);
  publish("usage-b", 200);
  require(spinUntil([&] {
    return overall && overall->accessibleName() == "Overall tokens 300";
  }), "background thread usage contributes to overall totals");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(selectThread(list, "usage-a"), "usage test selects first thread");
  require(spinUntil([&] { return thread && thread->accessibleName() == "Tokens 100"; }),
          "selected usage appears in the message header");
  auto* workspace = shell.findChild<QAbstractButton*>(QStringLiteral("conversationWorkspace"));
  require(workspace && workspace->accessibleName() == "Thread workspace: /tmp" &&
              !shell.findChild<QLineEdit*>(QStringLiteral("codexWorkspace")) &&
              !shell.findChild<QLabel*>(QStringLiteral("workspaceBreadcrumb")),
          "confirmed workspace appears in the thread header and leaves turn settings");
  publish("usage-b", 400);
  require(spinUntil([&] {
    return overall->accessibleName() == "Overall tokens 500" &&
           thread->accessibleName() == "Tokens 100";
  }), "background cumulative replacement updates overall totals, not the selected thread");
  require(selectThread(list, "usage-b"), "usage test selects second thread");
  require(spinUntil([&] { return thread->accessibleName() == "Tokens 400"; }),
          "thread selection switches the usage snapshot");
  require(thread->toolTip().contains("Estimated remaining: 950"),
          "context remaining uses the latest reported usage");
  applyThread(worker, "usage-empty");
  require(spinUntil([&] { return threadItem(list, "usage-empty", nullptr) != nullptr; }),
          "a thread without retained usage becomes selectable");
  require(selectThread(list, "usage-empty"), "selecting a thread without usage");
  require(spinUntil([&] { return thread->accessibleName() == "Tokens 0"; }) &&
              !thread->text().contains("Left"),
          "a thread without retained usage starts at zero and omits context");
  for (int width : {1100, 1800}) {
    shell.resize(width, 850);
    QCoreApplication::processEvents();
    if (qEnvironmentVariableIsSet("CODEXUI_CAPTURE_HEADER"))
      shell.grab().save(QStringLiteral("/tmp/codexui-shell-%1.png").arg(width));
    auto *status = shell.findChild<QLabel *>(QStringLiteral("globalStatusCaption"));
    auto *activity = shell.findChild<QLabel *>(QStringLiteral("threadTokenUsage"));
    require(overall && status && overall->x() + overall->width() <= status->x() &&
                activity && overall->property("tone") == activity->property("tone") &&
                overall->palette().color(QPalette::WindowText) == activity->palette().color(QPalette::WindowText) &&
                status->text() == "| Status" && !overall->text().contains('\n'),
            "footer usage precedes Status with the same strong text color as Last Activity");
  }
}

void applyScrollableThreadContent(WorkerLogic &worker, std::string threadId,
                                  std::string suffix) {
  const std::string turnId = "scroll-turn-" + suffix;
  const std::string itemId = "scroll-item-" + suffix;
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value(threadId)},
        {"turn", Value(Value::Object{{"id", Value(turnId)},
                                     {"status", Value("completed")}})}}}));
  std::string text;
  for (int line = 0; line < 200; ++line)
    text += "scrollable history line " + std::to_string(line) + '\n';
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       std::nullopt,
       {{"threadId", Value(std::move(threadId))},
        {"turnId", Value(turnId)},
        {"item", Value(Value::Object{{"id", Value(itemId)},
                                     {"type", Value("agentMessage")},
                                     {"text", Value(std::move(text))}})}}}));
}

void makeReady(WorkerLogic &worker) {
  static_cast<void>(worker.transportEvent("connected"));
  static_cast<void>(worker.bridgeState("test-controller", "controller",
                                       "test-controller", 1, "ready"));
}

void markThreadReady(FrontendSession &session, WorkerLogic &worker,
                     std::string_view id) {
  NodeRef thread;
  {
    auto read = FrontendSessionTestPeer::graph(session).tryRead();
    thread = read ? read->find({NodeKind::Thread, std::string(id)}) : NodeRef{};
  }
  if (thread)
    static_cast<void>(worker.threadHydration(thread, "ready"));
}

QTreeWidgetItem *threadItem(QTreeWidget *tree, std::string_view id,
                            QTreeWidgetItem *parent = nullptr) {
  const int count = parent ? parent->childCount()
                    : tree ? tree->topLevelItemCount()
                           : 0;
  for (int row = 0; row < count; ++row) {
    QTreeWidgetItem *item =
        parent ? parent->child(row) : tree->topLevelItem(row);
    if (item && item->data(0, Qt::UserRole).toString().toStdString() == id)
      return item;
    if (QTreeWidgetItem *found = threadItem(tree, id, item))
      return found;
  }
  return nullptr;
}

bool selectThread(QTreeWidget *list, std::string_view id) {
  QTreeWidgetItem *item = threadItem(list, id);
  if (!item)
    return false;
  list->setCurrentItem(item);
  spin();
  return list->currentItem() == item;
}

QAccessibleInterface *threadAccessible(QTreeWidget *tree,
                                       QTreeWidgetItem *item) {
  if (!tree || !item)
    return nullptr;
  std::vector<int> path;
  for (QTreeWidgetItem *current = item; current; current = current->parent())
    path.push_back(current->parent() ? current->parent()->indexOfChild(current)
                                     : tree->indexOfTopLevelItem(current));
  QAccessibleInterface *accessible =
      QAccessible::queryAccessibleInterface(tree);
  for (auto index = path.rbegin(); accessible && index != path.rend(); ++index)
    accessible = accessible->child(*index);
  return accessible;
}

QString threadAccessibleText(QTreeWidget *tree, QTreeWidgetItem *item,
                             QAccessible::Text kind) {
  QAccessibleInterface *accessible = threadAccessible(tree, item);
  return accessible ? accessible->text(kind) : QString{};
}

bool submit(codexui::ExpandingPromptEditor *editor, const QString &prompt) {
  if (!editor || !editor->isEnabled())
    return false;
  editor->setPlainText(prompt);
  return QMetaObject::invokeMethod(editor, "submitRequested",
                                   Qt::DirectConnection);
}

middle::ConversationCard *localPromptCard(ShellWidget &shell,
                                          std::string_view prompt) {
  for (QWidget *widget : shell.findChildren<QWidget *>()) {
    auto *card = dynamic_cast<middle::ConversationCard *>(widget);
    if (!card)
      continue;
    const auto *local =
        std::get_if<middle::LocalPromptData>(&card->data().payload);
    if (local && local->prompt == prompt)
      return card;
  }
  return nullptr;
}

middle::ConversationCard *agentMessageCard(ShellWidget &shell,
                                           std::string_view message) {
  const auto findMaterialized = [&]() -> middle::ConversationCard * {
    for (middle::ConversationCard *card :
         shell.findChildren<middle::ConversationCard *>()) {
      const auto *agent =
          std::get_if<middle::AgentMessageData>(&card->data().payload);
      if (agent && agent->text == message)
        return card;
    }
    return nullptr;
  };
  if (middle::ConversationCard *card = findMaterialized())
    return card;
  auto *view = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  if (!view)
    return nullptr;
  QModelIndex target;
  for (int row = 0; row < view->conversationModel()->rowCount(); ++row) {
    const middle::VisibleCardData *candidate =
        view->conversationModel()->card(row);
    const auto *agent =
        candidate ? std::get_if<middle::AgentMessageData>(&candidate->payload)
                  : nullptr;
    if (agent && agent->text == message) {
      target = view->conversationModel()->index(row);
      break;
    }
  }
  const QRect visible =
      view->visualRect(target).intersected(view->viewport()->rect());
  if (!target.isValid() || visible.isEmpty())
    return nullptr;
  const QPoint position = visible.center();
  QMouseEvent press(QEvent::MouseButtonPress, QPointF(position),
                    QPointF(position), view->viewport()->mapToGlobal(position),
                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(view->viewport(), &press);
  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(position),
                      QPointF(position),
                      view->viewport()->mapToGlobal(position), Qt::LeftButton,
                      Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(view->viewport(), &release);
  QCoreApplication::processEvents();
  return findMaterialized();
}

void graphNotificationsPrecedeRetirementRelease(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);

  std::size_t notifications = 0;
  bool ordinaryObserved = false;
  bool rescanObserved = false;
  bool observedAfterRescan = false;
  bool queuedGraphReadableAfterRescan = false;
  NodeRef ordinaryRemoved;
  NodeRef coalescedRemoved;
  session.setGraphChangedHandler([&](const GraphChanged &changed) {
    ++notifications;
    rescanObserved = rescanObserved || changed.rescanRequired;
    for (const NodeRef &node : changed.removed) {
      if (!node)
        continue;
      if (node->id() == NodeId{NodeKind::Thread, "ordinary-removal"}) {
        ordinaryRemoved = node;
        ordinaryObserved = true;
      } else if (node->id() == NodeId{NodeKind::Thread, "coalesced-removal"}) {
        coalescedRemoved = node;
        observedAfterRescan = rescanObserved && !changed.rescanRequired;
      }
    }
    for (const NodeRef &node : changed.affected) {
      if (!node || node->id() != NodeId{NodeKind::Thread, "coalesced-removal"})
        continue;
      auto read = session.nodeGraph().tryRead();
      queuedGraphReadableAfterRescan =
          rescanObserved && read && read->contains(node) &&
          stringFieldEquals(read->state(node), "name",
                            "queued-before-retirement");
    }
    session.acknowledgeUiDetached(changed.removed);
    return true;
  });

  applyThread(worker, "ordinary-removal");
  spin();
  NodeRef ordinary;
  {
    auto read = session.nodeGraph().tryRead();
    ordinary =
        read ? read->find({NodeKind::Thread, "ordinary-removal"}) : NodeRef{};
  }
  require(ordinary != nullptr,
          "worker update is visible through the shared graph");
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/deleted",
                                  std::nullopt,
                                  {{"threadId", Value("ordinary-removal")}}}));
  require(
      spinUntil([&] { return channels.qtToWorkerSizeApprox() != 0; }),
      "Qt receives removal and queues its typed retirement acknowledgement");

  std::vector<QtToWorkerMessage> commands = takeQtMessages(channels);
  NodeRef ordinaryAcknowledgement;
  for (QtToWorkerMessage &command : commands) {
    if (auto *action = std::get_if<NodeAction>(&command);
        action && action->kind == NodeActionKind::UiDetached)
      ordinaryAcknowledgement = std::move(action->target);
  }
  require(ordinaryObserved && ordinaryRemoved == ordinary &&
              ordinaryAcknowledgement == ordinary,
          "Qt observes the removed node before acknowledging its retirement");
  static_cast<void>(
      worker.acknowledgeUiDetached(std::move(ordinaryAcknowledgement)));
  {
    auto read = session.nodeGraph().tryRead();
    require(read && read->retiredCount() == 0,
            "the worker releases ordinary retirement only after the Qt "
            "acknowledgement");
  }

  applyThread(worker, "coalesced-removal");
  spin();
  NodeRef coalesced;
  {
    auto read = session.nodeGraph().tryRead();
    coalesced =
        read ? read->find({NodeKind::Thread, "coalesced-removal"}) : NodeRef{};
  }
  require(coalesced != nullptr, "coalescing fixture has a live shared node");

  GraphChange queuedBeforeRetirement;
  {
    auto write = FrontendSessionTestPeer::graph(session).write();
    write.setField(coalesced, "name", "queued-before-retirement");
    queuedBeforeRetirement = write.finish();
  }
  require(channels.sendGraphChanged(std::move(queuedBeforeRetirement)) ==
              ChannelSendStatus::Accepted,
          "an older graph change is queued before the coalesced retirement");

  std::size_t fillerCount = 0;
  for (;;) {
    ProtocolDiagnostic filler{{{"sequence", Value(fillerCount)}}, {}};
    const ChannelSendStatus status =
        channels.sendProtocolDiagnostic(filler);
    if (status == ChannelSendStatus::QueueFull)
      break;
    require(status == ChannelSendStatus::Accepted,
            "ordinary worker-to-Qt filler is admitted normally");
    ++fillerCount;
  }
  require(fillerCount + ThreadChannels::WorkerToQtReservedSlots + 1 ==
              ThreadChannels::WorkerToQtCapacity,
          "worker mailbox saturation preserves the terminal slot");

  const ChannelSendStatus coalescedStatus =
      worker.apply({DecodedMessageKind::ServerNotification,
                    "thread/deleted",
                    std::nullopt,
                    {{"threadId", Value("coalesced-removal")}}});
  require(coalescedStatus == ChannelSendStatus::CoalescedRescan,
          "a saturated graph notification becomes an explicit rescan");
  FrontendSessionTestPeer::drainWorkerMessages(session);
  if (!queuedGraphReadableAfterRescan)
    FrontendSessionTestPeer::drainWorkerMessages(session);
  require(observedAfterRescan && queuedGraphReadableAfterRescan &&
              channels.qtToWorkerSizeApprox() == 0 &&
              channels.workerToQtSizeApprox() != 0,
          "the rescan precedes an exact retirement callback, while an older "
          "graph callback can still read "
          "the retired node while acknowledgement waits for the backlog");
  while (channels.workerToQtSizeApprox() != 0 || channels.rescanPending())
    FrontendSessionTestPeer::drainWorkerMessages(session);
  require(channels.qtToWorkerSizeApprox() != 0,
          "Qt acknowledges the retirement after the stale backlog");

  commands = takeQtMessages(channels);
  NodeRef coalescedAcknowledgement;
  for (QtToWorkerMessage &command : commands) {
    if (auto *action = std::get_if<NodeAction>(&command);
        action && action->kind == NodeActionKind::UiDetached &&
        action->target == coalesced)
      coalescedAcknowledgement = std::move(action->target);
  }
  require(coalescedRemoved == coalesced &&
              coalescedAcknowledgement == coalesced,
          "rescan retirement carries the stable NodeRef through the "
          "acknowledgement");
  static_cast<void>(
      worker.acknowledgeUiDetached(std::move(coalescedAcknowledgement)));
  {
    auto read = session.nodeGraph().tryRead();
    require(read && read->retiredCount() == 0 && !read->contains(coalesced) &&
                coalesced,
            "coalesced retirement leaves graph membership only after Qt "
            "observation while external stable references remain safe");
  }
  require(notifications >= 4,
          "eventfd delivery exposes committed changes and synthesized rescan");
}

void massRetirementIsSliced(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);

  constexpr std::size_t NodeCount = 640;
  std::vector<NodeRef> nodes;
  nodes.reserve(NodeCount);
  {
    auto write = graph.write();
    for (std::size_t index = 0; index < NodeCount; ++index) {
      nodes.emplace_back(write.upsert(
          {NodeKind::Item, "mass-retired-" + std::to_string(index)}));
    }
    static_cast<void>(write.finish());
  }

  std::unordered_set<Node *> observed;
  std::size_t largestBatch = 0;
  std::uint64_t authorityRevision = 0;
  bool authorityBoundaryPreserved = true;
  NodeRef laterOrdinary;
  bool laterOrdinaryMisclassified = false;
  session.setGraphChangedHandler([&](const GraphChanged &changed) {
    if (changed.removed.empty())
      return true;
    largestBatch = std::max(largestBatch, changed.removed.size());
    for (const NodeRef &node : changed.removed) {
      if (!node)
        continue;
      if (node == laterOrdinary) {
        laterOrdinaryMisclassified = laterOrdinaryMisclassified ||
                                     changed.providerAuthorityRevision != 0;
      } else {
        observed.insert(node.get());
        authorityBoundaryPreserved =
            authorityBoundaryPreserved &&
            changed.providerAuthorityRevision == authorityRevision;
      }
    }
    session.acknowledgeUiDetached(changed.removed);
    return true;
  });

  GraphChange removal;
  {
    auto write = graph.write();
    const NodeRef connection =
        write.upsert({NodeKind::Connection, "connection"});
    authorityRevision = write.revision() + 1;
    write.setField(connection, "providerAuthorityRevision",
                   Value(authorityRevision));
    for (const NodeRef &node : nodes)
      write.remove(node);
    removal = write.finish();
  }
  removal.providerAuthorityRevision = authorityRevision;
  require(channels.sendGraphChanged(std::move(removal)) ==
              ChannelSendStatus::CoalescedRescan,
          "an oversized mass removal requests an explicit graph rescan even "
          "when the worker mailbox has space");

  FrontendSessionTestPeer::drainWorkerMessages(session);
  require(!observed.empty() && observed.size() <= 64 && largestBatch <= 64,
          "one Qt pass observes only a bounded retirement batch");

  {
    auto write = graph.write();
    laterOrdinary =
        write.upsert({NodeKind::Thread, "ordinary-after-provider-reset"});
    static_cast<void>(write.finish());
  }
  GraphChange laterRemoval;
  {
    auto write = graph.write();
    write.remove(laterOrdinary);
    laterRemoval = write.finish();
  }
  require(channels.sendGraphChanged(std::move(laterRemoval)) ==
              ChannelSendStatus::Accepted,
          "a later ordinary retirement remains directly deliverable");

  std::size_t acknowledgements = 0;
  for (std::size_t pass = 0; pass < 128; ++pass) {
    FrontendSessionTestPeer::drainWorkerMessages(session);
    std::vector<QtToWorkerMessage> commands = takeQtMessages(channels);
    for (QtToWorkerMessage &command : commands) {
      auto *action = std::get_if<NodeAction>(&command);
      if (!action || action->kind != NodeActionKind::UiDetached)
        continue;
      ++acknowledgements;
      static_cast<void>(
          worker.acknowledgeUiDetached(std::move(action->target)));
    }
    auto read = graph.tryRead();
    if (read && read->retiredCount() == 0 &&
        channels.workerToQtSizeApprox() == 0 &&
        channels.qtToWorkerSizeApprox() == 0)
      break;
  }

  auto read = graph.tryRead();
  require(observed.size() == NodeCount && acknowledgements == NodeCount + 1 &&
              largestBatch <= 64 && authorityBoundaryPreserved &&
              !laterOrdinaryMisclassified && read && read->retiredCount() == 0,
          "sliced mass retirement observes and acknowledges every NodeRef "
          "against its authority boundary with a bounded Qt graph read");
}

void timestampDetailsUseExistingShell(Configuration &configuration) {
  FrontendSession session(configuration);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session),
                     FrontendSessionTestPeer::channels(session));
  ShellWidget shell(session);
  shell.setStyleSheet(UiStyle::applicationStyleSheet());
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "timing-shell", "Timestamp layout qualification");
  static_cast<void>(
      worker.apply({DecodedMessageKind::ServerNotification,
                    "turn/started",
                    {},
                    {{"threadId", "timing-shell"},
                     {"turn", Value::Object{{"id", "timing-turn"},
                                            {"status", "inProgress"},
                                            {"startedAt", 1790000000}}}}}));
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       {},
       {{"threadId", "timing-shell"},
        {"turnId", "timing-turn"},
        {"startedAtMs", 1790000000123LL},
        {"item",
         Value::Object{
             {"id", "timing-item"},
             {"type", "agentMessage"},
             {"text", "A timestamp projected through the real shell."}}}}}));
  markThreadReady(session, worker, "timing-shell");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(
      spinUntil([&] { return threadItem(list, "timing-shell") != nullptr; }) &&
          selectThread(list, "timing-shell") && spinUntil([&] {
            return shell.findChild<QToolButton *>("cardTimingButton") !=
                   nullptr;
          }),
      "timestamp shell renders the authoritative fixture");
  auto *button = shell.findChild<QToolButton *>("cardTimingButton");
  if (!button)
    return;
  button->click();
  auto *details = shell.findChild<QPlainTextEdit *>("timingInfoView");
  require(spinUntil([&] {
            return details && details->isVisible() &&
                   details->toPlainText().contains(
                       "1790000000123 Unix milliseconds");
          }),
          "card action routes to the same existing Info panel through the "
          "worker projection");
  const QFont normal = shell.font();
  const QString destination =
      qEnvironmentVariable("CODEXUI_TIMESTAMP_SCREENSHOTS");
  if (!destination.isEmpty())
    QDir().mkpath(destination);
  for (int fontDelta : {0, 5}) {
    QFont font = normal;
    font.setPointSize(normal.pointSize() + fontDelta);
    shell.setFont(font);
    for (int width : {800, 1500}) {
      shell.resize(width, 850);
      spin(80);
      auto *card = shell.findChild<middle::ConversationCard *>();
      auto *copy =
          card ? card->findChild<QToolButton *>("cardCopyButton") : nullptr;
      require(card && copy && button->isVisible() &&
                  !button->geometry().intersects(copy->geometry()) &&
                  details->isVisible(),
              "full-shell timing remains accessible without overlapping Copy "
              "at narrow/wide widths and larger fonts");
      if (!destination.isEmpty())
        require(shell.grab().save(
                    destination +
                    QStringLiteral("/shell-timing-%1-font-%2-dpr-%3.png")
                        .arg(width)
                        .arg(fontDelta)
                        .arg(shell.devicePixelRatioF())),
                "capture full-shell timestamp layout");
    }
  }
  applyThread(worker, "timing-other", "Another thread");
  markThreadReady(session, worker, "timing-other");
  require(
      spinUntil([&] { return threadItem(list, "timing-other") != nullptr; }) &&
          selectThread(list, "timing-other") && spinUntil([&] {
            return details->toPlainText().contains("timing-other") &&
                   !details->toPlainText().contains("1790000000123");
          }),
      "thread switching retires the previous timing selection");
}

void selectedRemovalUnbindsBeforeWorkerRetirement(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "removed-selected", "Removed selected");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       std::nullopt,
       {{"threadId", Value("removed-selected")},
        {"turnId", Value("removed-turn")},
        {"item", Value(Value::Object{{"id", Value("removed-item")},
                                     {"type", Value("agentMessage")},
                                     {"text", Value("remove this card")}})}}}));
  markThreadReady(session, worker, "removed-selected");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(list, "removed-selected") != nullptr;
          }) &&
              selectThread(list, "removed-selected") && spinUntil([&] {
                return agentMessageCard(shell, "remove this card") != nullptr;
              }),
          "selected-removal fixture materializes its selected row and card");
  static_cast<void>(takeQtMessages(channels)); // discard hydration

  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/deleted",
                                  std::nullopt,
                                  {{"threadId", Value("removed-selected")}}}));
  require(spinUntil([&] { return channels.qtToWorkerSizeApprox() != 0; }),
          "selected removal clears Qt projections and queues retirement "
          "acknowledgements");
  std::vector<QtToWorkerMessage> acknowledgements = takeQtMessages(channels);
  std::size_t released = 0;
  for (QtToWorkerMessage &message : acknowledgements) {
    auto *action = std::get_if<NodeAction>(&message);
    if (!action || action->kind != NodeActionKind::UiDetached)
      continue;
    static_cast<void>(worker.acknowledgeUiDetached(std::move(action->target)));
    ++released;
  }
  spin(60); // exercises every deferred binding/render after releaseRetired()

  auto read = graph.tryRead();
  require(released != 0 && read && read->retiredCount() == 0 &&
              !threadItem(list, "removed-selected") &&
              !agentMessageCard(shell, "remove this card"),
          "deferred Qt work retains no released selected-thread NodeRef");
}

void settingsDraftsRetireWithProviderAndThreadIncarnations(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  auto *approval =
      shell.findChild<QComboBox *>(QStringLiteral("codexApproval"));
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  require(newThread && approval && list,
          "settings lifetime fixture exposes draft controls");
  if (!newThread || !approval || !list)
    return;
  newThread->click();
  approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
  require(approval->currentData() == QStringLiteral("never"),
          "a pre-admission settings draft records its authored value");

  static_cast<void>(worker.bridgeState("test-controller", "controller",
                                       "test-controller", 2, "ready",
                                       "empty provider replaced"));
  FrontendSessionTestPeer::drainWorkerMessages(session);
  require(spinUntil([&] {
            return threadItem(list, "draft:new-thread") &&
                   approval->currentData() == QStringLiteral("default");
          }),
          "a zero-thread provider replacement resets settings without losing "
          "the unsent new-thread draft or deferring invalidation");

  applyThread(worker, "settings-a", "Settings A");
  applyThread(worker, "settings-b", "Settings B");
  markThreadReady(session, worker, "settings-a");
  markThreadReady(session, worker, "settings-b");
  require(spinUntil([&] {
            return threadItem(list, "settings-a") &&
                   threadItem(list, "settings-b");
          }) &&
              selectThread(list, "settings-a") && spinUntil([&] {
                return approval->currentData() == QStringLiteral("default");
              }),
          "canonical settings threads replace the abandoned empty draft");

  approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
  require(selectThread(list, "settings-b") && spinUntil([&] {
            return approval->currentData() == QStringLiteral("default");
          }),
          "settings draft switches to the second canonical thread");
  approval->setCurrentIndex(approval->findData(QStringLiteral("untrusted")));
  require(selectThread(list, "settings-a") && spinUntil([&] {
            return approval->currentData() == QStringLiteral("never");
          }) &&
              selectThread(list, "settings-b") && spinUntil([&] {
                return approval->currentData() == QStringLiteral("untrusted");
              }),
          "ordinary A-to-B-to-A switching preserves each authored draft");

  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/deleted",
                                  std::nullopt,
                                  {{"threadId", Value("settings-a")}}}));
  require(spinUntil([&] { return !threadItem(list, "settings-a"); }),
          "explicit removal retires an unselected thread incarnation");
  applyThread(worker, "settings-a", "Recreated settings A");
  markThreadReady(session, worker, "settings-a");
  require(
      spinUntil([&] { return threadItem(list, "settings-a"); }) &&
          selectThread(list, "settings-a") && spinUntil([&] {
            return approval->currentData() == QStringLiteral("default");
          }),
      "reusing an explicitly removed canonical id starts with fresh settings");

  approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
  require(selectThread(list, "settings-b"),
          "provider-reset fixture retains a draft for its second thread");
  static_cast<void>(worker.bridgeState("test-controller", "controller",
                                       "test-controller", 3, "ready",
                                       "provider replaced"));
  spin(40);
  applyThread(worker, "settings-a", "Provider 3 settings A");
  applyThread(worker, "settings-b", "Provider 3 settings B");
  markThreadReady(session, worker, "settings-a");
  markThreadReady(session, worker, "settings-b");
  require(spinUntil([&] {
            return threadItem(list, "settings-a") &&
                   threadItem(list, "settings-b");
          }) &&
              selectThread(list, "settings-a") && spinUntil([&] {
                return approval->currentData() == QStringLiteral("default");
              }) &&
              selectThread(list, "settings-b") && spinUntil([&] {
                return approval->currentData() == QStringLiteral("default");
              }),
          "provider replacement retires all drafts before canonical ids are "
          "reused");
  static_cast<void>(takeQtMessages(channels));
}

void delayedRetirementCannotEraseRecreatedThread(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "reused-thread", "Old incarnation");
  applyScrollableThreadContent(worker, "reused-thread", "old");
  markThreadReady(session, worker, "reused-thread");

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *approval =
      shell.findChild<QComboBox *>(QStringLiteral("codexApproval"));
  auto *view = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  middle::ComposerPane *composer = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>())
    if (auto *candidate = dynamic_cast<middle::ComposerPane *>(widget)) {
      composer = candidate;
      break;
    }
  require(list && approval && view && composer &&
              spinUntil([&] { return threadItem(list, "reused-thread"); }) &&
              selectThread(list, "reused-thread"),
          "delayed-retirement fixture binds its original incarnation");
  if (!list || !approval || !view || !composer)
    return;
  approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
  static_cast<void>(spinUntil(
      [&] { return view->verticalScrollBar()->maximum() > 0; }, 3000));
  view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
  view->verticalScrollBar()->triggerAction(QAbstractSlider::SliderSingleStepSub);
  require(view->modeForThread("reused-thread") ==
              middle::ConversationView::Mode::Paused,
          "the original incarnation owns paused viewport state");
  static_cast<void>(takeQtMessages(channels));

  NodeRef original;
  GraphChange removal;
  {
    auto write = graph.write();
    original = write.find({NodeKind::Thread, "reused-thread"});
    write.remove(original);
    removal = write.finish();
  }
  NodeRef replacement;
  GraphChange recreation;
  {
    NodeState state;
    state.fields = {{"name", Value("New incarnation")},
                    {"cwd", Value("/tmp")},
                    {"hydrationState", Value("ready")},
                    {"approvalPolicy", Value("on-request")}};
    auto write = graph.write();
    replacement =
        write.upsert({NodeKind::Thread, "reused-thread"}, std::move(state));
    recreation = write.finish();
  }
  FrontendSessionTestPeer::deliverGraphChanged(
      session, GraphChanged{recreation.revision, {}, {}, true, {}, 0});
  applyScrollableThreadContent(worker, "reused-thread", "new");
  require(spinUntil([&] {
            return approval->currentData() == QStringLiteral("on-request");
          }) &&
              original && replacement && original != replacement &&
              view->modeForThread("reused-thread") ==
                  middle::ConversationView::Mode::Following,
          "the latest-state rescan binds a fresh node and presentation state");

  approval->setCurrentIndex(approval->findData(QStringLiteral("untrusted")));
  static_cast<void>(spinUntil(
      [&] { return view->verticalScrollBar()->maximum() > 0; }, 3000));
  view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
  view->verticalScrollBar()->triggerAction(QAbstractSlider::SliderSingleStepSub);
  const std::vector<QtToWorkerMessage> reboundMessages =
      takeQtMessages(channels);
  const std::size_t hydrationCount =
      std::ranges::count_if(reboundMessages, [&](const auto &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::Hydrate &&
               action->target == replacement;
      });

  FrontendSessionTestPeer::deliverGraphChanged(
      session, GraphChanged{removal.revision, std::move(removal.affected),
                            std::move(removal.removed), false,
                            std::move(removal.childListsChanged), 0});
  spin();
  require(
      hydrationCount == 1 &&
          composer->turnSettings().touched(TurnSettingField::Approval) &&
          composer->turnSettings().values()[TurnSettingField::Approval] ==
              "untrusted" &&
          view->modeForThread("reused-thread") ==
              middle::ConversationView::Mode::Paused &&
          list->currentItem() == threadItem(list, "reused-thread"),
      "a delayed old removal preserves the selected replacement's settings, "
      "viewport state, and single hydration");
}

void slicedProviderRetirementPreservesFreshSelection(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "sliced-reuse", "Provider one");
  applyScrollableThreadContent(worker, "sliced-reuse", "provider-one");
  markThreadReady(session, worker, "sliced-reuse");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *approval =
      shell.findChild<QComboBox *>(QStringLiteral("codexApproval"));
  auto *view = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  middle::ComposerPane *composer = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>())
    if (auto *candidate = dynamic_cast<middle::ComposerPane *>(widget)) {
      composer = candidate;
      break;
    }
  require(list && approval && view && composer &&
              spinUntil([&] { return threadItem(list, "sliced-reuse"); }) &&
              selectThread(list, "sliced-reuse"),
          "sliced provider fixture binds its original selected thread");
  if (!list || !approval || !view || !composer)
    return;
  static_cast<void>(takeQtMessages(channels));

  {
    auto write = graph.write();
    for (std::size_t index = 0; index < 640; ++index)
      static_cast<void>(write.upsert(
          {NodeKind::Item, "provider-retired-" + std::to_string(index)}));
    static_cast<void>(write.finish());
  }
  require(worker.bridgeState("test-controller", "controller", "test-controller",
                             2, "ready", "sliced provider replacement") ==
              ChannelSendStatus::CoalescedRescan,
          "an oversized provider replacement enters bounded rescan delivery");
  FrontendSessionTestPeer::drainWorkerMessages(session);

  applyThread(worker, "sliced-reuse", "Provider two");
  applyScrollableThreadContent(worker, "sliced-reuse", "provider-two");
  markThreadReady(session, worker, "sliced-reuse");
  NodeRef replacement;
  {
    auto read = graph.tryRead();
    replacement =
        read ? read->find({NodeKind::Thread, "sliced-reuse"}) : NodeRef{};
  }
  FrontendSessionTestPeer::drainWorkerMessages(session);
  for (int pass = 0;
       pass < 32 &&
       (!replacement || composer->turnSettings().context().threadIncarnation !=
                            replacement->incarnation());
       ++pass)
    QCoreApplication::processEvents(QEventLoop::AllEvents, 0);
  require(replacement &&
              composer->turnSettings().context().threadIncarnation ==
                  replacement->incarnation() &&
              approval->currentData() == QStringLiteral("default") &&
              view->modeForThread("sliced-reuse") ==
                  middle::ConversationView::Mode::Following,
          "the fresh same-id thread binds before later retirement slices");

  approval->setCurrentIndex(approval->findData(QStringLiteral("untrusted")));
  static_cast<void>(spinUntil(
      [&] { return view->verticalScrollBar()->maximum() > 0; }, 3000));
  view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
  view->verticalScrollBar()->triggerAction(QAbstractSlider::SliderSingleStepSub);
  std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  const std::size_t hydrationCount =
      std::ranges::count_if(messages, [&](const auto &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::Hydrate &&
               action->target == replacement;
      });
  std::size_t retirements = 0;
  const auto releaseRetirements = [&](std::vector<QtToWorkerMessage> batch) {
    for (QtToWorkerMessage &message : batch) {
      auto *action = std::get_if<NodeAction>(&message);
      if (!action || action->kind != NodeActionKind::UiDetached)
        continue;
      ++retirements;
      static_cast<void>(
          worker.acknowledgeUiDetached(std::move(action->target)));
    }
  };
  releaseRetirements(std::move(messages));
  for (int pass = 0; pass < 32; ++pass) {
    FrontendSessionTestPeer::drainWorkerMessages(session);
    releaseRetirements(takeQtMessages(channels));
    auto read = graph.tryRead();
    if (read && read->retiredCount() == 0)
      break;
  }
  const bool retained =
      hydrationCount == 1 && retirements > 512 &&
      composer->turnSettings().touched(TurnSettingField::Approval) &&
      composer->turnSettings().values()[TurnSettingField::Approval] ==
          "untrusted" &&
      view->modeForThread("sliced-reuse") ==
          middle::ConversationView::Mode::Paused &&
      list->currentItem() == threadItem(list, "sliced-reuse");
  if (!retained)
    std::cerr << "sliced provider: hydrations=" << hydrationCount
              << " retirements=" << retirements << " touched="
              << composer->turnSettings().touched(TurnSettingField::Approval)
              << " approval="
              << composer->turnSettings().values()[TurnSettingField::Approval]
              << " paused="
              << (view->modeForThread("sliced-reuse") ==
                  middle::ConversationView::Mode::Paused)
              << " selected="
              << (list->currentItem() == threadItem(list, "sliced-reuse"))
              << '\n';
  require(
      retained,
      "late provider-retirement slices preserve one fresh binding, authored "
      "settings, and viewport state");
}

void splitterHandleDrivesInteractiveConversationResize(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  spin();
  auto *splitter =
      shell.findChild<QSplitter *>(QStringLiteral("workspaceSplitter"));
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  QWidget *handle = splitter ? splitter->handle(1) : nullptr;
  require(splitter && conversation && handle,
          "workspace exposes its splitter and conversation resize surface");
  if (!handle || !conversation)
    return;

  const QPoint local = handle->rect().center();
  QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), QPointF(local),
                    handle->mapToGlobal(local), Qt::LeftButton, Qt::LeftButton,
                    Qt::NoModifier);
  QApplication::sendEvent(handle, &press);
  const bool activated =
      conversation->property("conversationInteractiveResizeActive").toBool();
  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(local),
                      QPointF(local), handle->mapToGlobal(local),
                      Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(handle, &release);
  require(activated &&
              !conversation->property("conversationInteractiveResizeActive")
                   .toBool() &&
              conversation->property("conversationInteractiveResizeSettlements")
                      .toULongLong() == 1,
          "splitter press and release bracket one interactive resize burst");
}

void applicationFontChangeRegeneratesUiGeometry(Configuration &configuration) {
  const QFont originalFont = QApplication::font();
  const QString originalStyleSheet = qApp->styleSheet();
  qApp->setStyleSheet(codexui::UiStyle::applicationStyleSheet());
  {
    FrontendSession session(configuration);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    spin();

    auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
        QStringLiteral("upcomingPromptEditor"));
    auto *brandTitle =
        shell.findChild<QLabel *>(QStringLiteral("codexBrandTitle"));
    auto *topBar = shell.findChild<QFrame *>(QStringLiteral("topBar"));
    auto *statusBar =
        shell.findChild<QFrame *>(QStringLiteral("customStatusBar"));
    auto *statusAttribution =
        shell.findChild<QLabel *>(QStringLiteral("statusAttribution"));
    auto *conversation =
        shell.findChild<QFrame *>(QStringLiteral("conversation"));
    require(editor && brandTitle && topBar && statusBar && statusAttribution &&
                conversation,
            "the shell exposes its font-dependent and statically styled "
            "surfaces");
    if (editor && brandTitle && topBar && statusBar && statusAttribution &&
        conversation) {
      require(statusAttribution->isVisible() && statusAttribution->width() > 0,
              "the footer attribution retains visible intrinsic width");
      require(statusAttribution->text().contains(
                  QStringLiteral("href=\"https://github.com/volkerchristian\">"
                                 "Volker Christian</a>")),
              "the footer links Volker Christian to the author's GitHub account");
      require(statusAttribution->text().contains(
                  QStringLiteral("href=\"https://github.com/openai/codex\">"
                                 "Codex</a>")),
              "the footer links Codex to its official repository");
      const QImage topPixels = topBar->grab().toImage();
      const QImage statusPixels = statusBar->grab().toImage();
      const QImage conversationPixels = conversation->grab().toImage();
      require(
          topPixels.pixelColor(topPixels.width() - 2, 2) ==
                  QColor(QString::fromLatin1(codexui::UiStyle::panel)) &&
              topPixels.pixelColor(topPixels.width() - 2,
                                   topPixels.height() - 1) ==
                  QColor(QString::fromLatin1(codexui::UiStyle::divider)) &&
              statusPixels.pixelColor(statusPixels.width() - 2,
                                      statusPixels.height() - 2) ==
                  QColor(QString::fromLatin1(codexui::UiStyle::raised)) &&
              statusPixels.pixelColor(statusPixels.width() - 2, 0) ==
                  QColor(QString::fromLatin1(codexui::UiStyle::divider)) &&
              conversationPixels.pixelColor(2, 2) ==
                  QColor(QString::fromLatin1(codexui::UiStyle::appBackground)),
          "centralizing shell chrome preserves its exact background and edge "
          "pixels");

      QString longDraft;
      for (int line = 0; line < 30; ++line)
        longDraft += QStringLiteral("font-dependent line\n");
      editor->setPlainText(longDraft);
      shell.activateWindow();
      editor->setFocus(Qt::OtherFocusReason);
      spin();
      require(QApplication::focusWidget() == editor &&
                  editor->height() == editor->maximumHeight() &&
                  editor->verticalScrollBar()->maximum() > 0,
              "the font-change fixture begins focused at the old scrollable "
              "editor maximum");
      const QString baselineStyleSheet = qApp->styleSheet();
      const int baselineMaximumHeight = editor->maximumHeight();
      QPointer<codexui::ExpandingPromptEditor> editorIdentity(editor);
      QPointer<QLabel> titleIdentity(brandTitle);
      StyleChangeProbe styleProbe;
      editor->installEventFilter(&styleProbe);

      QFont enlarged = originalFont;
      const qreal pointSize = QFontInfo(originalFont).pointSizeF();
      enlarged.setPointSizeF((pointSize > 0.0 ? pointSize : 10.0) + 2.0);
      QApplication::setFont(enlarged);
      const QString expectedStyleSheet =
          codexui::UiStyle::applicationStyleSheet();
      const bool regenerated = spinUntil(
          [&] { return qApp->styleSheet() == expectedStyleSheet; }, 500);
      require(regenerated && expectedStyleSheet != baselineStyleSheet,
              "one application-font event regenerates the shared stylesheet");
      if (!regenerated)
        qApp->setStyleSheet(expectedStyleSheet);
      spin();

      const QString enlargedStyleSheet = qApp->styleSheet();
      const auto *statusCaption = shell.findChild<QLabel *>(
          QStringLiteral("globalStatusCaption"));
      require(statusCaption && statusCaption->width() >=
                                   statusCaption->minimumSizeHint().width(),
              "the status caption accommodates the enlarged application font");
      const int expectedEditorMaximum =
          editor->fontMetrics().lineSpacing() *
              codexui::ExpandingPromptEditor::maximumVisibleLineCount() +
          10;
      require(editor->maximumHeight() == expectedEditorMaximum &&
                  editor->height() == expectedEditorMaximum &&
                  expectedEditorMaximum > baselineMaximumHeight &&
                  editor->verticalScrollBar()->maximum() > 0,
              "the existing editor remeasurement uses its current font for "
              "both maximum and visible height");
      const int titlePixelSize = QFontInfo(brandTitle->font()).pixelSize();
      QFont largerTitleFont = brandTitle->font();
      largerTitleFont.setPixelSize(titlePixelSize + 1);
      require(titlePixelSize > 0 &&
                  QFontMetrics(brandTitle->font()).height() <= 36 &&
                  QFontMetrics(largerTitleFont).height() > 36,
              "the brand title is the largest current-font size that fits its "
              "unchanged 36-pixel lockup");
      require(editorIdentity == editor && titleIdentity == brandTitle &&
                  QApplication::focusWidget() == editor &&
                  styleProbe.styleChanges > 0,
              "font regeneration retains the same focused editor and brand "
              "objects");

      spin();
      const QRect settledEditorGeometry = editor->geometry();
      const QRect settledTitleGeometry = brandTitle->geometry();
      const QImage settledTitlePixels = brandTitle->grab().toImage();
      spin();
      require(editor->geometry() == settledEditorGeometry &&
                  brandTitle->geometry() == settledTitleGeometry &&
                  brandTitle->grab().toImage() == settledTitlePixels,
              "the real font transition settles before the no-op probe");
      styleProbe.styleChanges = 0;
      const QRect editorGeometry = editor->geometry();
      const QRect titleGeometry = brandTitle->geometry();
      const QImage titlePixels = brandTitle->grab().toImage();
      QEvent identicalFontEvent(QEvent::ApplicationFontChange);
      QApplication::sendEvent(qApp, &identicalFontEvent);
      spin();
      require(qApp->styleSheet() == enlargedStyleSheet &&
                  styleProbe.styleChanges == 0 &&
                  editor->geometry() == editorGeometry &&
                  brandTitle->geometry() == titleGeometry &&
                  brandTitle->grab().toImage() == titlePixels &&
                  editorIdentity == editor && titleIdentity == brandTitle &&
                  QApplication::focusWidget() == editor,
              "an identical application-font event is a semantic pixel, "
              "geometry, focus, identity, and stylesheet no-op");
      editor->removeEventFilter(&styleProbe);
      auto *subtitle = shell.findChild<QLabel *>("codexBrandSubtitle");
      require(subtitle, "the brand exposes its subtitle");
      if (subtitle) {
        QWidget *lockup = brandTitle->parentWidget();
        for (int points : {9, 16, 24, 32, 9}) {
          QFont font = originalFont;
          font.setPointSize(points);
          QApplication::setFont(font);
          spin();
          require(lockup->height() >= subtitle->fontMetrics().height() &&
                      lockup->rect().contains(subtitle->geometry()) &&
                      lockup->rect().contains(brandTitle->geometry()) &&
                      subtitle->height() >= subtitle->fontMetrics().height(),
                  "brand text fits its natural container through enlarged "
                  "font transitions without clipping or invalid clamp bounds");
          const QRect subtitleGeometry = subtitle->geometry();
          QEvent noOp(QEvent::ApplicationFontChange);
          QApplication::sendEvent(qApp, &noOp);
          spin();
          require(subtitle->geometry() == subtitleGeometry &&
                      titleIdentity == brandTitle,
                  "an unchanged font preserves brand geometry and identity");
        }
      }
    }
  }
  QApplication::setFont(originalFont);
  qApp->setStyleSheet(originalStyleSheet);
  spin();
}

void removedAffectedOptimisticRetryDoesNotReadReleasedNode(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  spin(30);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  if (newThread)
    newThread->click();
  spin(30);
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  require(newThread && threadItem(list, "draft:new-thread") && editor &&
              submit(editor, QStringLiteral("retain optimistic selection")),
          "same-transaction removal fixture starts an optimistic creation");
  static_cast<void>(takeQtMessages(channels));

  GraphChange affectedAndRemoved;
  NodeRef removedPrompt;
  {
    auto write = graph.write();
    NodeRef thread = write.upsert({NodeKind::Thread, "transient-thread"});
    NodeRef turn = write.upsert({NodeKind::Turn, "transient-turn"});
    NodeState state;
    state.status = NodeStatus::Pending;
    state.fields = {{"type", Value("localPrompt")},
                    {"local", Value(true)},
                    {"createsThread", Value(true)},
                    {"submissionId", Value(std::uint64_t{99})},
                    {"dispatchState", Value("queued")}};
    removedPrompt = write.upsert({NodeKind::Item, "transient-local-prompt"},
                                 std::move(state));
    write.setParent(thread, turn);
    write.setParent(turn, removedPrompt);
    write.remove(removedPrompt);
    affectedAndRemoved = write.finish();
  }
  require(std::ranges::find(affectedAndRemoved.affected, removedPrompt) !=
                  affectedAndRemoved.affected.end() &&
              std::ranges::find(affectedAndRemoved.removed, removedPrompt) !=
                  affectedAndRemoved.removed.end() &&
              messageAdmitted(
                  channels.sendGraphChanged(std::move(affectedAndRemoved))),
          "one notification may carry the same stable ref as affected and "
          "removed");

  // Force every graph-reading handler onto its non-blocking Qt retry path.
  // FrontendSession can still collect the stable removed ref and defer graph
  // membership release until its typed acknowledgement reaches the worker.
  auto contended = graph.write();
  FrontendSessionTestPeer::drainWorkerMessages(session);
  static_cast<void>(contended.finish());

  static_cast<void>(spinUntil(
      [&] { return channels.qtToWorkerSizeApprox() != 0; }, 3000));
  std::vector<QtToWorkerMessage> acknowledgements = takeQtMessages(channels);
  bool released = false;
  for (QtToWorkerMessage &message : acknowledgements) {
    auto *action = std::get_if<NodeAction>(&message);
    if (!action || action->kind != NodeActionKind::UiDetached ||
        action->target != removedPrompt)
      continue;
    static_cast<void>(worker.acknowledgeUiDetached(std::move(action->target)));
    released = true;
  }
  spin(80); // executes the delayed reconciliation after releaseRetired()

  auto read = graph.tryRead();
  require(released && read && read->retiredCount() == 0 &&
              !read->find(removedPrompt->id()) &&
              threadItem(list, "draft:new-thread") == list->currentItem(),
          "delayed optimistic reconciliation validates graph membership "
          "before reading a released affected-and-removed ref");
}

void typedActionsAreExactOnceAndBounded(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  applyThread(worker, "typed-action-target");
  spin();

  NodeRef target;
  {
    auto read = session.nodeGraph().tryRead();
    target = read ? read->find({NodeKind::Thread, "typed-action-target"})
                  : NodeRef{};
  }

  NodeAction authored;
  authored.target = target;
  authored.kind = NodeActionKind::SubmitPrompt;
  authored.promptText = "  exact authored prompt  ";
  authored.attachments.push_back(
      {"/tmp/exact.bin", "exact.bin", "application/octet-stream",
       std::vector<std::uint8_t>{0, 1, 2, 127, 254, 255}});
  authored.payload.emplace("model", Value("current-model"));
  authored.correlation = "typed-once";
  const char *promptStorage = authored.promptText.data();
  const std::uint8_t *attachmentStorage =
      authored.attachments.front().bytes->data();
  require(session.sendNodeAction(authored) == ChannelSendStatus::Accepted &&
              !authored.target && authored.promptText.empty() &&
              authored.attachments.empty(),
          "typed admission moves newly-authored data out of Qt exactly once");

  const EventFd::DrainResult exactWake = channels.drainQtToWorkerWake();
  QtToWorkerMessage received;
  const bool gotOne = channels.tryReceiveForWorker(received);
  const NodeAction *receivedAction =
      gotOne ? std::get_if<NodeAction>(&received) : nullptr;
  require(exactWake.status == EventFd::DrainStatus::Drained &&
              exactWake.count == 1 && receivedAction &&
              receivedAction->target == target &&
              receivedAction->kind == NodeActionKind::SubmitPrompt &&
              receivedAction->promptText == "  exact authored prompt  " &&
              receivedAction->promptText.data() == promptStorage &&
              receivedAction->attachments.front().bytes->data() ==
                  attachmentStorage &&
              receivedAction->correlation == "typed-once" &&
              !channels.tryReceiveForWorker(received),
          "one Qt action produces one FIFO payload and one wake");

  RuntimeAction naturallyAuthored{RuntimeActionKind::ConfigureConnection};
  naturallyAuthored.payload = {{"transport", Value("invalid-for-fixture")}};
  require(session.sendRuntimeAction(naturallyAuthored) ==
              ChannelSendStatus::Accepted,
          "the frontend admits a naturally authored action without requiring "
          "widgets to manufacture protocol correlation");
  const EventFd::DrainResult correlatedWake = channels.drainQtToWorkerWake();
  const bool gotCorrelated = channels.tryReceiveForWorker(received);
  const RuntimeAction *correlatedAction =
      gotCorrelated ? std::get_if<RuntimeAction>(&received) : nullptr;
  require(correlatedWake.status == EventFd::DrainStatus::Drained &&
              correlatedWake.count == 1 && correlatedAction &&
              correlatedAction->correlation.starts_with("ui-action-") &&
              !channels.tryReceiveForWorker(received),
          "FrontendSession assigns one bounded correlation before enqueueing "
          "a real UI action");

  std::size_t admissions = 0;
  for (;;) {
    RuntimeAction filler;
    filler.kind = RuntimeActionKind::RefreshThreads;
    filler.correlation = "filler-" + std::to_string(admissions);
    const ChannelSendStatus status = session.sendRuntimeAction(filler);
    if (status == ChannelSendStatus::QueueFull)
      break;
    require(status == ChannelSendStatus::Accepted,
            "ordinary typed filler is admitted normally");
    ++admissions;
  }
  require(admissions + 1 == ThreadChannels::QtToWorkerCapacity,
          "Qt mailbox reserves one bounded slot for shutdown");

  NodeAction rejected;
  rejected.target = target;
  rejected.kind = NodeActionKind::SubmitPrompt;
  rejected.promptText = "retain this input";
  rejected.attachments.push_back(
      {"/tmp/retained.txt", "retained.txt", "text/plain", std::nullopt});
  const NodeAction unchanged = rejected;
  require(session.sendNodeAction(rejected) == ChannelSendStatus::QueueFull &&
              rejected == unchanged,
          "queue saturation rejects visibly without consuming user input");

  NodeAction materialized;
  materialized.target = target;
  materialized.kind = NodeActionKind::PromptMaterialized;
  NodeAction duplicateMaterialized = materialized;
  require(session.sendNodeAction(materialized) == ChannelSendStatus::Accepted &&
              !materialized.target &&
              session.sendNodeAction(duplicateMaterialized) ==
                  ChannelSendStatus::Accepted &&
              !duplicateMaterialized.target,
          "idempotent materialization acknowledgement remains durably "
          "admitted when the bounded mailbox is saturated");

  const EventFd::DrainResult saturatedWake = channels.drainQtToWorkerWake();
  std::size_t drained = 0;
  bool onlyFillers = true;
  while (channels.tryReceiveForWorker(received)) {
    const RuntimeAction *filler = std::get_if<RuntimeAction>(&received);
    onlyFillers = onlyFillers && filler &&
                  filler->correlation == "filler-" + std::to_string(drained);
    ++drained;
  }
  require(saturatedWake.status == EventFd::DrainStatus::Drained &&
              saturatedWake.count == admissions && drained == admissions &&
              onlyFillers,
          "a rejected non-idempotent action adds no payload and no wake");

  FrontendSessionTestPeer::drainWorkerMessages(session);
  const EventFd::DrainResult acknowledgementWake =
      channels.drainQtToWorkerWake();
  const bool gotAcknowledgement = channels.tryReceiveForWorker(received);
  const NodeAction *acknowledgement =
      gotAcknowledgement ? std::get_if<NodeAction>(&received) : nullptr;
  require(acknowledgementWake.status == EventFd::DrainStatus::Drained &&
              acknowledgementWake.count == 1 && acknowledgement &&
              acknowledgement->kind == NodeActionKind::PromptMaterialized &&
              acknowledgement->target == target &&
              !channels.tryReceiveForWorker(received),
          "mailbox recovery emits one exact materialization acknowledgement "
          "after duplicate saturated admissions");
}

void qtHeartbeatSurvivesLargeInboundTraffic(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "traffic-thread", "Traffic thread");
  markThreadReady(session, worker, "traffic-thread");
  auto *threadList =
      shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(threadList, "traffic-thread") != nullptr;
          }),
          "large-traffic fixture materializes the existing thread list");
  require(selectThread(threadList, "traffic-thread"),
          "large-traffic fixture binds the real conversation view");
  static_cast<void>(takeQtMessages(channels)); // discard the hydration action

  std::atomic_bool producerFinished = false;
  std::atomic_bool midpointReady = false;
  std::atomic_bool abortWait = false;
  std::atomic_bool heartbeatObservedAtMidpoint = false;
  std::atomic_size_t coalescedNotifications = 0;
  std::atomic_uint64_t heartbeatCount = 0;
  std::uint64_t heartbeatsWithBacklog = 0;

  QTimer heartbeat;
  heartbeat.setInterval(0);
  QObject::connect(&heartbeat, &QTimer::timeout, &heartbeat, [&] {
    heartbeatCount.fetch_add(1, std::memory_order_relaxed);
    if (channels.workerToQtSizeApprox() != 0 || channels.rescanPending())
      ++heartbeatsWithBacklog;
  });
  heartbeat.start();

  constexpr std::size_t DeltaCount = 4096;
  std::thread producer([&] {
    const auto publish = [&](DecodedMessage message) {
      const ChannelSendStatus status = worker.apply(std::move(message));
      if (status == ChannelSendStatus::CoalescedRescan ||
          status == ChannelSendStatus::CoalescedRescanWakeFailed)
        coalescedNotifications.fetch_add(1, std::memory_order_relaxed);
    };
    publish(
        {DecodedMessageKind::ServerNotification,
         "turn/started",
         std::nullopt,
         {{"threadId", Value("traffic-thread")},
          {"turn", Value(Value::Object{{"id", Value("traffic-turn")},
                                       {"status", Value("inProgress")}})}}});
    publish({DecodedMessageKind::ServerNotification,
             "item/started",
             std::nullopt,
             {{"threadId", Value("traffic-thread")},
              {"turnId", Value("traffic-turn")},
              {"item", Value(Value::Object{{"id", Value("traffic-item")},
                                           {"type", Value("agentMessage")},
                                           {"text", Value("")}})}}});

    for (std::size_t index = 0; index < DeltaCount; ++index) {
      const bool lastItem = index + 1 == DeltaCount;
      publish({DecodedMessageKind::ServerNotification,
               "item/started",
               std::nullopt,
               {{"threadId", Value("traffic-thread")},
                {"turnId", Value("traffic-turn")},
                {"item",
                 Value(Value::Object{
                     {"id", Value("background-item-" + std::to_string(index))},
                     {"type", Value(lastItem ? "agentMessage" : "reasoning")},
                     {"text", Value(lastItem ? "latest visible item" : "")},
                     {"status", Value("running")}})}},
               {},
               static_cast<std::int64_t>(index + 1)});
      publish({DecodedMessageKind::ServerNotification,
               "item/agentMessage/delta",
               std::nullopt,
               {{"threadId", Value("traffic-thread")},
                {"turnId", Value("traffic-turn")},
                {"itemId", Value("traffic-item")},
                {"delta", Value("x")}}});
      if (index == DeltaCount / 2) {
        midpointReady.store(true, std::memory_order_release);
        const std::uint64_t before =
            heartbeatCount.load(std::memory_order_acquire);
        while (!abortWait.load(std::memory_order_acquire) &&
               heartbeatCount.load(std::memory_order_acquire) == before)
          std::this_thread::yield();
        heartbeatObservedAtMidpoint.store(
            heartbeatCount.load(std::memory_order_acquire) != before,
            std::memory_order_release);
      }
    }
    producerFinished.store(true, std::memory_order_release);
  });

  QElapsedTimer deadline;
  deadline.start();
  // Let the worker establish a real saturated backlog before Qt begins
  // pumping events. The worker then pauses at the midpoint until the Qt timer
  // proves it can run while that backlog is being drained.
  while (!midpointReady.load(std::memory_order_acquire) &&
         deadline.elapsed() < 5000)
    std::this_thread::yield();
  while (!producerFinished.load(std::memory_order_acquire) &&
         deadline.elapsed() < 5000)
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
  abortWait.store(true, std::memory_order_release);
  producer.join();
  const bool drained = spinUntil(
      [&] {
        return channels.workerToQtSizeApprox() == 0 &&
               !channels.rescanPending();
      },
      2000);
  const bool renderedLatest = spinUntil(
      [&] { return agentMessageCard(shell, "latest visible item") != nullptr; },
      2000);
  heartbeat.stop();

  std::string streamedText;
  std::uint64_t loadedItems = 0;
  std::int64_t latestActivity = 0;
  {
    auto read = session.nodeGraph().tryRead();
    const NodeRef item =
        read ? read->find(scopedItemNodeId(
                   scopedTurnNodeId("traffic-thread", "traffic-turn"),
                   "traffic-item"))
             : NodeRef{};
    const Value *textValue = item ? field(read->state(item), "text") : nullptr;
    if (textValue && textValue->asString())
      streamedText = *textValue->asString();
    const NodeRef thread =
        read ? read->find({NodeKind::Thread, "traffic-thread"}) : NodeRef{};
    const NodeRef turn =
        read ? read->find(scopedTurnNodeId("traffic-thread", "traffic-turn"))
             : NodeRef{};
    const Value *activity =
        thread ? field(read->state(thread), "localActivityAt") : nullptr;
    if (turn)
      loadedItems = read->childCount(turn);
    if (activity && activity->asInt64())
      latestActivity = *activity->asInt64();
  }
  require(producerFinished.load(std::memory_order_acquire),
          "the distinct-item producer completes within the responsiveness "
          "budget");
  require(drained, "Qt drains the bounded graph notification backlog");
  require(heartbeatObservedAtMidpoint.load(std::memory_order_acquire) &&
              heartbeatCount.load(std::memory_order_acquire) > 1 &&
              heartbeatsWithBacklog > 0,
          "Qt heartbeat runs while the distinct-item backlog is nonempty");
  require(renderedLatest,
          "the visible existing widget reaches the latest streamed state");
  require(streamedText.size() == DeltaCount && loadedItems == DeltaCount + 1 &&
              latestActivity == static_cast<std::int64_t>(DeltaCount),
          "large inbound traffic leaves complete distinct-item, stream, and "
          "thread-activity state");
  require(coalescedNotifications.load(std::memory_order_acquire) != 0,
          "large inbound traffic uses explicit notification coalescing");
}

void conversationPresentationBurstIsFrameBounded(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  constexpr int ItemCount = 24;
  makeReady(worker);
  applyThread(worker, "bounded-stream-thread", "Bounded stream thread");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("bounded-stream-thread")},
        {"turn", Value(Value::Object{{"id", Value("bounded-stream-turn")},
                                     {"status", Value("inProgress")}})}}}));
  for (int index = 0; index < ItemCount; ++index) {
    static_cast<void>(worker.apply(
        {DecodedMessageKind::ServerNotification,
         "item/started",
         std::nullopt,
         {{"threadId", Value("bounded-stream-thread")},
          {"turnId", Value("bounded-stream-turn")},
          {"item",
           Value(Value::Object{
               {"id", Value("bounded-stream-item-" + std::to_string(index))},
               {"type", Value("agentMessage")},
               {"text", Value("initial-" + std::to_string(index))}})}}}));
  }
  markThreadReady(session, worker, "bounded-stream-thread");

  auto *threadList =
      shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(threadList, "bounded-stream-thread") != nullptr;
          }),
          "the bounded streaming fixture reaches the thread pane");
  require(selectThread(threadList, "bounded-stream-thread"),
          "the bounded streaming fixture binds the conversation view");
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  require(conversation && spinUntil([&] {
            return conversation->conversationModel()->rowCount() == ItemCount &&
                   !conversation->structuralStagingActive() &&
                   conversation->viewport()->updatesEnabled();
          }, 2000),
          "the bounded streaming fixture exposes its complete initial model");
  if (!conversation)
    return;

  std::vector<NodeRef> items;
  items.reserve(ItemCount);
  {
    auto read = graph.tryRead();
    for (int index = 0; read && index < ItemCount; ++index) {
      items.push_back(read->find(scopedItemNodeId(
          scopedTurnNodeId("bounded-stream-thread", "bounded-stream-turn"),
          "bounded-stream-item-" + std::to_string(index))));
    }
  }
  require(items.size() == ItemCount &&
              std::ranges::all_of(items,
                                  [](const NodeRef &item) { return !!item; }),
          "the bounded streaming fixture resolves every exact item target");
  if (items.size() != ItemCount ||
      !std::ranges::all_of(items, [](const NodeRef &item) { return !!item; }))
    return;

  qulonglong settledConstructions = conversation->property("conversationCardConstructions").toULongLong();
  int stableAdmissionPasses = 0;
  require(spinUntil([&] {
              const auto* status = shell.findChild<QLabel*>(QStringLiteral("globalStatusLabel"));
              const auto constructions = conversation->property("conversationCardConstructions").toULongLong();
              stableAdmissionPasses = constructions == settledConstructions ? stableAdmissionPasses + 1 : 0;
              settledConstructions = constructions;
              return status && status->text() == QStringLiteral("Ready") && stableAdmissionPasses >= 3;
          }),
          "initial chrome and card admission settle before measuring stream work");
  const qulonglong threadRoutesBefore =
      shell.property("threadPaneRoutes").toULongLong();
  const qulonglong inspectorRoutesBefore =
      shell.property("inspectorRoutes").toULongLong();
  const qulonglong shellCommitsBefore =
      shell.property("shellRenderCommits").toULongLong();
  const qulonglong constructionsBefore =
      conversation->property("conversationCardConstructions").toULongLong();
  shell.setProperty("conversationPresentationRowsProcessed", qulonglong{0});
  shell.setProperty("conversationPresentationMaxRowsPerPass", qulonglong{0});
  shell.setProperty("conversationPresentationDeferredPasses", qulonglong{0});

  bool admitted = true;
  for (int index = 0; index < ItemCount; ++index) {
    GraphChange change;
    {
      auto write = graph.write();
      write.setField(items[static_cast<std::size_t>(index)], "text",
                     Value("final-" + std::to_string(index)));
      change = write.finish();
    }
    admitted = messageAdmitted(channels.sendGraphChanged(std::move(change))) &&
               admitted;
  }
  require(admitted, "every distinct presentation delta enters the Qt queue");

  const bool finalStatePresented = spinUntil(
      [&] {
        if (conversation->conversationModel()->rowCount() != ItemCount)
          return false;
        for (int row = 0; row < ItemCount; ++row) {
          const middle::VisibleCardData *card =
              conversation->conversationModel()->card(row);
          const auto *message =
              card ? std::get_if<middle::AgentMessageData>(&card->payload)
                   : nullptr;
          if (!message || message->text != "final-" + std::to_string(row))
            return false;
        }
        return true;
      },
      2000);
  require(finalStatePresented,
          "a multi-frame presentation burst reaches every latest graph value");

  // One already-scheduled timer may have become redundant as the final pass
  // emptied the queue. Measure only after that timer has had time to fire.
  spin(40);
  const qulonglong idleCommits =
      shell.property("paneCommitInvocations").toULongLong();
  spin(80);
  require(
      shell.property("conversationPresentationRowsProcessed").toULongLong() ==
              ItemCount &&
          shell.property("conversationPresentationMaxRowsPerPass")
                  .toULongLong() <=
              shell.property("conversationPresentationRowsPerPassBudget")
                  .toULongLong() &&
          shell.property("conversationPresentationDeferredPasses")
                  .toULongLong() >= 2,
      "ordinary conversation projection is capped per GUI frame");
  require(shell.property("paneCommitInvocations").toULongLong() == idleCommits,
          "an empty presentation queue schedules no idle pane commits");
  std::cout << "stream routes threads=" << threadRoutesBefore << ':' << shell.property("threadPaneRoutes").toULongLong()
            << " inspector=" << inspectorRoutesBefore << ':' << shell.property("inspectorRoutes").toULongLong()
            << " chrome=" << shellCommitsBefore << ':' << shell.property("shellRenderCommits").toULongLong()
            << " constructions=" << constructionsBefore << ':' << conversation->property("conversationCardConstructions").toULongLong()
            << '\n';
  require(
      shell.property("threadPaneRoutes").toULongLong() == threadRoutesBefore &&
          shell.property("inspectorRoutes").toULongLong() ==
              inspectorRoutesBefore &&
          shell.property("shellRenderCommits").toULongLong() ==
              shellCommitsBefore &&
          conversation->property("conversationCardConstructions")
                  .toULongLong() == constructionsBefore,
      "stream coalescing leaves unrelated panes and QWidget population alone");
}

void threadPresentationBurstYieldsBetweenRows(Configuration &configuration) {
#if QT_CONFIG(accessibility)
  FrontendSession session(configuration);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, FrontendSessionTestPeer::channels(session));
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  constexpr int RowCount = 8;
  for (int index = 0; index < RowCount; ++index)
    applyThread(worker, "yield-thread-" + std::to_string(index),
                "Original " + std::to_string(index));
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(list, "yield-thread-7") != nullptr;
          }),
          "the targeted thread burst has resident tree items");
  if (!list || !threadItem(list, "yield-thread-7"))
    return;
  spin(80);
  std::vector<QTreeWidgetItem *> identities;
  std::vector<NodeRef> targets;
  {
    auto read = graph.tryRead();
    for (int index = 0; read && index < RowCount; ++index) {
      const std::string id = "yield-thread-" + std::to_string(index);
      identities.push_back(threadItem(list, id));
      targets.push_back(read->find({NodeKind::Thread, id}));
    }
  }
  require(targets.size() == RowCount &&
              std::ranges::all_of(targets, [](const auto &target) { return !!target; }),
          "every targeted thread row has an exact live graph identity");
  if (targets.size() != RowCount ||
      !std::ranges::all_of(targets, [](const auto &target) { return !!target; }))
    return;
  for (auto *item : identities)
    static_cast<void>(threadAccessible(list, item));

  std::unordered_set<QAccessible::Id> presented;
  std::size_t rowsBeforeYield = 0;
  bool yielded = false;
  tests::AccessibilityEventProbe events(
      [&](const tests::AccessibilityEventRecord &event) {
        if (event.type != QAccessible::NameChanged ||
            !event.name.startsWith(QStringLiteral("Updated ")) ||
            !presented.insert(event.target).second)
          return;
        if (presented.size() == 1)
          QTimer::singleShot(0, &shell, [&] {
            rowsBeforeYield = presented.size();
            yielded = true;
          });
        // A single row consumes the 8 ms deadline. The scheduler must yield
        // before starting another row, regardless of machine speed.
        QThread::msleep(10);
      });
  for (int index = 0; index < RowCount; ++index) {
    GraphChange change;
    {
      auto write = graph.write();
      write.setField(targets[index], "name", Value("Updated " + std::to_string(index)));
      change = write.finish();
    }
    FrontendSessionTestPeer::deliverGraphChanged(
        session, GraphChanged{change.revision, std::move(change.affected),
                              std::move(change.removed), false,
                              std::move(change.childListsChanged), 0});
  }
  require(spinUntil([&] { return yielded && presented.size() == RowCount; }),
          "deferred targeted thread rows eventually all reach the UI");
  if (rowsBeforeYield != 1)
    std::cerr << "Targeted thread rows before event-loop yield: "
              << rowsBeforeYield << '\n';
  require(rowsBeforeYield == 1,
          "targeted thread updates yield after one over-budget row");
  for (int index = 0; index < RowCount; ++index) {
    auto *item = threadItem(list, "yield-thread-" + std::to_string(index));
    require(item && item == identities[index] &&
                threadAccessibleText(list, item, QAccessible::Name) ==
                    QStringLiteral("Updated %1").arg(index),
            "budgeted thread updates retain row identities and latest titles");
  }
  spin(40);
  const auto idleCommits = shell.property("paneCommitInvocations").toULongLong();
  spin(40);
  require(shell.property("paneCommitInvocations").toULongLong() == idleCommits,
          "an emptied thread-row queue schedules no idle commits");
#else
  static_cast<void>(configuration);
#endif
}

void graphBackedShellPreservesDraftsAndPrompts(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  AnimationDurationStyle normalMotion(100);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "shell-thread", "Shared graph thread");
  markThreadReady(session, worker, "shell-thread");
  require(spinUntil([&] {
            auto *list =
                shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
            return threadItem(list, "shell-thread") != nullptr;
          }),
          "the existing thread widget materializes from shared graph nodes");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  if (list)
    list->setStyle(&normalMotion);
  require(selectThread(list, "shell-thread"),
          "selecting the graph-backed row binds the existing conversation");
  static_cast<void>(takeQtMessages(channels)); // Hydrate is tested elsewhere.

  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "thread/status/changed",
       std::nullopt,
       {{"threadId", Value("shell-thread")}, {"status", Value("cancelled")}}}));
  auto *conversationState =
      shell.findChild<QLabel *>(QStringLiteral("conversationState"));
  require(spinUntil([&] {
            return conversationState &&
                   conversationState->text() == QStringLiteral("interrupted") &&
                   conversationState->property("tone").toString() ==
                       QStringLiteral("warning");
          }),
          "the conversation heading consumes the canonical status tone");

  channels.failNextWorkerToQtWakeForTest();
  const ChannelSendStatus wakeFailure = worker.apply(
      {DecodedMessageKind::ServerNotification, "thread/name/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("shell-thread")},
                     {"threadName", Value("Wake-recovered thread")}}});
  const bool wakeRecovered = spinUntil([&] {
    QTreeWidgetItem *item = threadItem(list, "shell-thread");
    return channels.workerToQtSizeApprox() == 0 &&
           threadAccessibleText(list, item, QAccessible::Name) ==
               QStringLiteral("Wake-recovered thread");
  });
  require(wakeFailure == ChannelSendStatus::AcceptedWakeFailed &&
              deliveryGuaranteed(wakeFailure) && wakeFailed(wakeFailure) &&
              wakeRecovered,
          "Qt's bounded recovery drain renders a graph update after a failed "
          "worker wake");

  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  auto *approval =
      shell.findChild<QComboBox *>(QStringLiteral("codexApproval"));
  if (approval)
    approval->setCurrentIndex(approval->findData(QStringLiteral("untrusted")));
  const QString exact =
      QStringLiteral("  graph prompt stays exact\n\nincluding blank lines\n\n");
  require(submit(editor, exact), "the real composer emits its submit action");
  std::vector<QtToWorkerMessage> actions = takeQtMessages(channels);
  NodeAction prompt;
  std::size_t promptCount = 0;
  for (QtToWorkerMessage &message : actions) {
    if (auto *action = std::get_if<NodeAction>(&message);
        action && action->kind == NodeActionKind::SubmitPrompt) {
      prompt = std::move(*action);
      ++promptCount;
    }
  }
  const auto authoredApproval = prompt.payload.find("approvalPolicy");
  require(promptCount == 1 && prompt.target && approval &&
              approval->currentData() == QStringLiteral("untrusted") &&
              prompt.target->id() == NodeId{NodeKind::Thread, "shell-thread"} &&
              prompt.promptText == exact.toStdString() &&
              authoredApproval != prompt.payload.end() &&
              authoredApproval->second.asString() &&
              *authoredApproval->second.asString() == "untrusted" && editor &&
              editor->toPlainText().isEmpty(),
          "the composer emits one typed prompt with exact authored settings "
          "and blank lines");

  PromptTransition transition = worker.admitPrompt(
      std::move(prompt), std::nullopt, QDateTime::currentMSecsSinceEpoch());
  const NodeRef localPrompt =
      transition.command ? transition.command->localPrompt : NodeRef{};
  require(
      localPrompt != nullptr,
      "the worker turns an admitted action into the one shared prompt node");
  require(spinUntil([&] {
            return localPromptCard(shell, exact.toStdString()) != nullptr;
          }),
          "the visible existing card renders directly from the prompt node");
  middle::ConversationCard *card = localPromptCard(shell, exact.toStdString());
  QTimer *pendingAnimation =
      card ? card->findChild<QTimer *>(QStringLiteral("pendingAnimationTimer"))
           : nullptr;
  require(card && pendingAnimation && !pendingAnimation->isActive(),
          "the optimistically inserted Turn/You card begins calm");
  require(spinUntil([&] { return pendingAnimation->isActive(); }, 1500),
          "the unacknowledged Turn/You card starts feedback at its fixed "
          "one-second admission deadline");

  editor->setPlainText(QStringLiteral("unsent editor draft"));
  static_cast<void>(worker.apply({DecodedMessageKind::ClientResult,
                                  "model/list",
                                  ProtocolRequestId("catalog-refresh"),
                                  {{"models", Value(Value::Array{})}}}));
  spin(40);
  require(
      editor->toPlainText() == QStringLiteral("unsent editor draft") &&
          localPromptCard(shell, exact.toStdString()) == card &&
          pendingAnimation->isActive(),
      "unrelated graph updates preserve local editor text and card identity");

  auto *threadAnimation =
      shell.findChild<QTimer *>(QStringLiteral("optimisticThreadAnimation"));
  require(threadAnimation && threadAnimation->isActive(),
          "the selected thread card shares the Turn/You pending animation");
  static_cast<void>(worker.completePrompt(localPrompt, true, {}, "shell-turn"));
  spin(60);
  require(pendingAnimation->isActive() && threadAnimation->isActive(),
          "request acceptance preserves both pending animations");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       std::nullopt,
       {{"threadId", "shell-thread"},
        {"turnId", "shell-turn"},
        {"item", Value::Object{{"id", "shell-user"},
                               {"type", "userMessage"},
                               {"text", exact.toStdString()},
                               {"clientId",
                                transition.command->clientUserMessageId}}}}}));
  require(spinUntil([&] {
            return card->data().kind == middle::CardKind::UserMessage &&
                   !pendingAnimation->isActive() &&
                   !threadAnimation->isActive();
          }),
          "authoritative history entry stops both animations on the same card");
}

void conversationProjectionRetriesWithoutAnotherGraphNotification(
    Configuration &configuration) {
  FrontendSession session(configuration);
  auto &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, FrontendSessionTestPeer::channels(session));
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "projection-retry");
  applyScrollableThreadContent(worker, "projection-retry", "retry");
  markThreadReady(session, worker, "projection-retry");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *view = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QAbstractScrollArea *>(QStringLiteral("conversationScroll")));
  require(spinUntil([&] { return threadItem(list, "projection-retry"); }) &&
              selectThread(list, "projection-retry") && view &&
              spinUntil([&] { return view->conversationModel()->rowCount() == 1; }),
          "projection retry starts from a fully presented thread");
  if (!view || view->conversationModel()->rowCount() != 1)
    return;
  spin(100);
  GraphChange change;
  {
    auto write = graph.write();
    const auto thread = write.find({NodeKind::Thread, "projection-retry"});
    const auto turn = write.children(thread).front();
    NodeState state;
    state.fields = {{"type", "agentMessage"}, {"text", "Previously pending row"}};
    const auto item = write.upsert({NodeKind::Item, "projection-retry-added"},
                                   std::move(state));
    write.setParent(turn, item);
    change = write.finish();
  }
  FrontendSessionTestPeer::deliverGraphChanged(
      session, {change.revision, {}, {}, true, {}, 0});
  {
    // Hold the writer across the existing deferred projection start. Releasing
    // an unchanged transaction emits no notification to rescue a lost retry.
    auto contended = graph.write();
    spin(650);
    static_cast<void>(contended.finish());
  }
  require(spinUntil([&] { return view->conversationModel()->rowCount() == 2; }, 3000),
          "a contended projection retries after unlock without another event");
}

void initialHydrationRetainsAllLoadedRowsWithBoundedResidency(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "bounded-history", "Bounded history");
  const ProtocolRequestId seedHistoryId("shell-history-seed");
  const WorkerApplyResult seedHistory =
      worker.applyDetailed({DecodedMessageKind::ClientRequest,
                            "thread/turns/list",
                            seedHistoryId,
                            {{"threadId", Value("bounded-history")}}});
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ClientResult,
       "thread/turns/list",
       seedHistoryId,
       {{"data", Value(Value::Array{})}, {"nextCursor", Value("older-page")}},
       seedHistory.primary}));
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("bounded-history")},
        {"turn", Value(Value::Object{{"id", Value("bounded-turn")},
                                     {"status", Value("completed")}})}}}));
  for (std::size_t index = 0; index < 100; ++index) {
    const std::string id = "bounded-item-" + std::to_string(index);
    const std::string type = index == 0 ? "userMessage" : "agentMessage";
    static_cast<void>(
        worker.apply({DecodedMessageKind::ServerNotification,
                      "item/started",
                      std::nullopt,
                      {{"threadId", Value("bounded-history")},
                       {"turnId", Value("bounded-turn")},
                       {"item", Value(Value::Object{{"id", Value(id)},
                                                    {"type", Value(type)},
                                                    {"text", Value(id)}})}}}));
  }

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "bounded-history"); }),
          "bounded history appears in the established thread pane");
  require(selectThread(list, "bounded-history"),
          "bounded history can be selected");
  static_cast<void>(takeQtMessages(channels));
  require(shell.findChildren<middle::ConversationCard *>().empty(),
          "partial pre-hydration history creates no conversation QWidget");

  markThreadReady(session, worker, "bounded-history");
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QAbstractScrollArea *>(
          QStringLiteral("conversationScroll")));
  require(conversation && spinUntil([&] {
            return conversation->structuralStagingActive() ||
                   conversation->conversationModel()->rowCount() == 100;
          }, 3000),
          "large initial history either stages rich visible rows or commits a "
          "complete resident frame immediately");
  require(!conversation || !conversation->structuralStagingActive() ||
              conversation->conversationModel()->rowCount() == 0,
          "hidden preparation leaves the prior complete model exposed");
  const qulonglong stageStarts =
      conversation->property("structuralStageStarts").toULongLong();
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "item/agentMessage/delta",
                                  std::nullopt,
                                  {{"threadId", Value("bounded-history")},
                                   {"turnId", Value("bounded-turn")},
                                   {"itemId", Value("bounded-item-99")},
                                   {"delta", Value(" latest")}}}));
  require(spinUntil(
              [&] {
                return conversation->conversationModel()->rowCount() == 100 &&
                       !conversation->structuralStagingActive();
              },
              2000),
          "the first atomic model frame contains every loaded graph item");
  require(conversation->materializedCardCount() <= 48 &&
              shell
                  .findChildren<QWidget *>(
                      QStringLiteral("conversationCardPlaceholder"))
                  .empty(),
          "the complete 100-row frame keeps QWidget work viewport "
          "proportional");
  require(spinUntil([&] {
            const middle::VisibleCardData *tail =
                conversation->conversationModel()->card(
                    conversation->conversationModel()->rowCount() - 1);
            const auto *agent =
                tail ? std::get_if<middle::AgentMessageData>(&tail->payload)
                     : nullptr;
            return agent && agent->text == "bounded-item-99 latest";
          }),
          "the live delta reaches its exact indexed tail row");
  middle::ConversationCard *latestCard = nullptr;
  const bool latestMaterialized = spinUntil([&] {
    latestCard = agentMessageCard(shell, "bounded-item-99 latest");
    return latestCard != nullptr;
  });
  require(conversation->property("structuralStageStarts").toULongLong() ==
                  stageStarts &&
              latestMaterialized,
          "a live canonical update patches the hidden target without "
          "restarting or starving structural staging");

  QPushButton *loadMore =
      shell.findChild<QPushButton *>(QStringLiteral("conversationLoadMore"));
  require(loadMore && loadMore->isVisible() &&
              loadMore->text() == QStringLiteral("Load earlier activities"),
          "provider continuation exposes one provider-owned history action");

  NodeRef historyThread;
  {
    auto read = session.nodeGraph().tryRead();
    historyThread =
        read ? read->find({NodeKind::Thread, "bounded-history"}) : NodeRef{};
  }
  DecodedMessage pendingRequest{DecodedMessageKind::ClientRequest,
                                "thread/turns/list",
                                ProtocolRequestId("shell-history-pending"),
                                {{"threadId", Value("bounded-history")}}};
  pendingRequest.requestTarget = historyThread;
  const WorkerApplyResult pending =
      worker.applyDetailed(std::move(pendingRequest));
  require(historyThread && pending.primary && spinUntil([&] {
            return loadMore && loadMore->isVisible() &&
                   !loadMore->isEnabled() &&
                   loadMore->text() ==
                       QStringLiteral("Loading earlier activities");
          }),
          "the exact graph Operation disables the existing history control");
#if QT_CONFIG(accessibility)
  QAccessibleInterface *historyAccessibility =
      loadMore ? QAccessible::queryAccessibleInterface(loadMore) : nullptr;
  QAccessibleInterface *conversationListAccessibility =
      conversation
          ? QAccessible::queryAccessibleInterface(conversation->viewport())
          : nullptr;
  require(historyAccessibility && historyAccessibility->state().disabled &&
              conversationListAccessibility &&
              conversationListAccessibility->state().busy,
          "the Shell history control and list expose graph-derived pending "
          "semantics");
#endif
  static_cast<void>(
      worker.apply({DecodedMessageKind::ClientError,
                    "thread/turns/list",
                    ProtocolRequestId("shell-history-pending"),
                    {{"code", Value(-32001)}, {"message", Value("retry")}},
                    pending.primary}));
  require(spinUntil([&] {
            return loadMore && loadMore->isEnabled() &&
                   loadMore->text() ==
                       QStringLiteral("Load earlier activities");
          }),
          "retiring the same graph Operation re-enables the same control");
#if QT_CONFIG(accessibility)
  historyAccessibility =
      loadMore ? QAccessible::queryAccessibleInterface(loadMore) : nullptr;
  require(historyAccessibility && !historyAccessibility->state().disabled &&
              conversationListAccessibility &&
              !conversationListAccessibility->state().busy,
          "history retry readiness clears the native disabled and list busy "
          "states");
#endif
  const qulonglong pagingResetsBefore = conversation->conversationModel()
                                            ->property("modelResetCount")
                                            .toULongLong();
  if (loadMore)
    loadMore->click();
  const std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  const std::size_t loadHistoryActions =
      std::ranges::count_if(messages, [&](const QtToWorkerMessage &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::LoadHistory &&
               action->target == historyThread;
      });
  require(loadHistoryActions == 1 &&
              conversation->conversationModel()->rowCount() == 100 &&
              !conversation->structuralStagingActive(),
          "Load Earlier sends one provider action without changing loaded "
          "model membership");

  auto* first = shell.findChild<QToolButton*>(QStringLiteral("conversationFirstTurn"));
  require(first && first->isEnabled(), "First is available on retained paginated history");
  if (first) {
      first->click();
  }
  const auto firstMessages = takeQtMessages(channels);
  require(std::ranges::any_of(firstMessages,
                              [&](const QtToWorkerMessage& message) {
                                  const auto* action = std::get_if<NodeAction>(&message);
                                  const auto* throughFirst = action ? valueMember(action->payload, "throughFirst") : nullptr;
                                  return action && action->kind == NodeActionKind::LoadHistory && action->target == historyThread &&
                                         throughFirst && throughFirst->asBool() && *throughFirst->asBool();
                              }),
          "First uses the existing target-owned history action with explicit through-beginning intent");

  const ProtocolRequestId olderPageId("shell-history-older-page");
  DecodedMessage olderPageRequest{DecodedMessageKind::ClientRequest,
                                  "thread/turns/list",
                                  olderPageId,
                                  {{"threadId", Value("bounded-history")},
                                   {"cursor", Value("older-page")}}};
  olderPageRequest.requestTarget = historyThread;
  const WorkerApplyResult olderPage =
      worker.applyDetailed(std::move(olderPageRequest));
  Value::Array olderItems{
      Value(Value::Object{{"id", Value("bounded-older-root")},
                          {"type", Value("userMessage")},
                          {"text", Value("Earlier loaded prompt")}})};
  Value::Array olderTurns{
      Value(Value::Object{{"id", Value("bounded-older-turn")},
                          {"items", Value(std::move(olderItems))}})};
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ClientResult,
       "thread/turns/list",
       olderPageId,
       {{"data", Value(std::move(olderTurns))}, {"nextCursor", Value(nullptr)}},
       olderPage.primary}));
  require(spinUntil(
              [&] {
                return conversation->conversationModel()->rowCount() == 101 &&
                       !conversation->structuralStagingActive();
              },
              2000),
          "the provider page prepends its loaded row in one complete frame");
  require(conversation->materializedCardCount() <= 48 && loadMore &&
              !loadMore->isVisible(),
          "the final provider page preserves bounded QWidget residency and "
          "retires its continuation control");
  require(conversation->conversationModel()
                  ->property("modelResetCount")
                  .toULongLong() == pagingResetsBefore,
          "the provider page extends the current model without an authority "
          "reset");
}

void completedLiveAgentAppearsWithoutThreadReselection(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "live-final", "Live final");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("live-final")},
        {"turn", Value(Value::Object{
                     {"id", Value("live-turn")},
                     {"items", Value(Value::Array{Value(Value::Object{
                                   {"id", Value("live-prompt")},
                                   {"type", Value("userMessage")},
                                   {"text", Value("Prompt")}})})}})}}}));
  markThreadReady(session, worker, "live-final");

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "live-final"); }) &&
              selectThread(list, "live-final"),
          "the live completion fixture selects its hydrated thread");
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QAbstractScrollArea *>(
          QStringLiteral("conversationScroll")));
  require(conversation, "the live completion fixture owns a conversation");
  if (!conversation)
    return;
  auto options = conversation->presentationOptions();
  options.showCodexUpdates = false;
  conversation->setPresentationOptions(options);

  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       std::nullopt,
       {{"threadId", Value("live-final")},
        {"turnId", Value("live-turn")},
        {"item", Value(Value::Object{{"id", Value("live-response")},
                                     {"type", Value("agentMessage")},
                                     {"phase", Value("final_answer")}})}}}));
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "item/agentMessage/delta",
                                  std::nullopt,
                                  {{"threadId", Value("live-final")},
                                   {"turnId", Value("live-turn")},
                                   {"itemId", Value("live-response")},
                                   {"delta", Value("Visible immediately")}}}));
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/completed",
       std::nullopt,
       {{"threadId", Value("live-final")},
        {"turnId", Value("live-turn")},
        {"item",
         Value(Value::Object{{"id", Value("live-response")},
                             {"type", Value("agentMessage")},
                             {"phase", Value("final_answer")},
                             {"text", Value("Visible immediately")}})}}}));
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/completed",
       std::nullopt,
       {{"threadId", Value("live-final")},
        {"turn", Value(Value::Object{{"id", Value("live-turn")}})}}}));

  require(spinUntil(
              [&] {
                middle::ConversationCard *card =
                    agentMessageCard(shell, "Visible immediately");
                return card && !card->isHidden();
              },
              1000),
          "a completed live response becomes visible without thread "
          "reselection");
}

void completedAnswerSurvivesAnOlderConversationSnapshot(Configuration& configuration) {
    for (const std::string scenario : {"commentary", "final_answer", "rescan"}) {
        const std::string initialPhase = scenario == "rescan" ? "commentary" : scenario;
        FrontendSession session(configuration);
        auto& graph = FrontendSessionTestPeer::graph(session);
        auto& channels = FrontendSessionTestPeer::channels(session);
        WorkerLogic worker(graph, channels);
        ShellWidget shell(session);
        shell.resize(1500, 850);
        shell.show();
        makeReady(worker);
        applyThread(worker, "snapshot-answer", "Snapshot answer");
        static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                        "turn/started",
                                        {},
                                        {{"threadId", "snapshot-answer"},
                                         {"turn", Value::Object{{"id", "answer-turn"},
                                                                {"status", "inProgress"},
                                                                {"items",
                                                                 Value::Array{Value::Object{
                                                                     {"id", "prompt"}, {"type", "userMessage"}, {"text", "Prompt"}}}}}}}}));
        const auto publishAnswer = [&](std::string method, std::string phase, std::string text) {
            static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                            std::move(method),
                                            {},
                                            {{"threadId", "snapshot-answer"},
                                             {"turnId", "answer-turn"},
                                             {"item", Value::Object{{"id", "answer"},
                                                                    {"type", "agentMessage"},
                                                                    {"phase", std::move(phase)},
                                                                    {"text", std::move(text)}}}}}));
        };
        publishAnswer("item/started", initialPhase, "");
        markThreadReady(session, worker, "snapshot-answer");
        auto* list = shell.findChild<QTreeWidget*>("threadList");
        auto* view = dynamic_cast<middle::ConversationView*>(shell.findChild<QWidget*>("conversationScroll"));
        const bool initialReady = view && spinUntil([&] { return threadItem(list, "snapshot-answer"); }) &&
                                  selectThread(list, "snapshot-answer") && spinUntil([&] {
                                      return view->presentedThreadId() == "snapshot-answer" && !view->structuralStagingActive() &&
                                             view->conversationModel()->rowCount() == 2;
                                  });
        require(initialReady, "the conversation already contains the unfinished message");
        if (initialReady) {
            auto options = view->presentationOptions();
            options.showCodexUpdates = false;
            view->setPresentationOptions(options);
            spin();
            NodeRef thread;
            if (auto read = graph.tryRead()) {
                thread = read->find({NodeKind::Thread, "snapshot-answer"});
            }
            if (scenario == "rescan") {
                {
                    auto write = graph.write();
                    const auto answer = write.find(scopedItemNodeId(scopedTurnNodeId("snapshot-answer", "answer-turn"), "answer"));
                    write.setField(answer, "phase", "final_answer");
                    write.setField(answer, "text", "Final text survives the snapshot");
                    static_cast<void>(write.finish());
                }
                FrontendSessionTestPeer::deliverGraphChanged(session, {graph.publishedRevision(), {}, {}, true, {}, 0});
                static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                                "item/completed",
                                                {},
                                                {{"threadId", "snapshot-answer"},
                                                 {"turnId", "answer-turn"},
                                                 {"item", Value::Object{{"id", "prompt"},
                                                                        {"type", "userMessage"},
                                                                        {"text", "A newer prompt update"}}}}}));
                FrontendSessionTestPeer::drainWorkerMessages(session);
            } else {
                class CompleteWhileSnapshotIsQueued final : public QObject {
                public:
                    std::function<void()> complete;
                    bool intercepted = false;

                protected:
                    bool eventFilter(QObject* watched, QEvent* event) override {
                        if (watched == qApp && event->type() == QEvent::MetaCall && !intercepted) {
                            intercepted = true;
                            complete();
                        }
                        return false;
                    }
                } completion;
                completion.complete = [&] {
                    publishAnswer("item/completed", "final_answer", "Final text survives the snapshot");
                    FrontendSessionTestPeer::drainWorkerMessages(session);
                };
                static_cast<void>(worker.threadHydration(thread, "loading"));
                static_cast<void>(worker.threadHydration(thread, "ready"));
                FrontendSessionTestPeer::drainWorkerMessages(session);
                qApp->installEventFilter(&completion);
                const bool snapshotQueued = spinUntil([&] { return completion.intercepted; });
                qApp->removeEventFilter(&completion);
                require(snapshotQueued, "item completion overtakes the queued snapshot callback");
            }
            const auto answerVisible = [&] {
                NodeRef answer;
                if (auto read = graph.tryRead()) {
                    answer = read->find(scopedItemNodeId(scopedTurnNodeId("snapshot-answer", "answer-turn"), "answer"));
                }
                const auto index = view->conversationModel()->indexForTarget(answer);
                const auto* card = index.isValid() ? view->conversationModel()->card(index.row()) : nullptr;
                const auto* message = card ? std::get_if<middle::AgentMessageData>(&card->payload) : nullptr;
                return message && message->phase == "final_answer" && message->text == "Final text survives the snapshot" &&
                       view->isCardContentVisible(answer);
            };
            require(spinUntil(answerVisible), scenario + " displays the final text without another event");
            static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                            "turn/completed",
                                            {},
                                            {{"threadId", "snapshot-answer"},
                                             {"turn", Value::Object{{"id", "answer-turn"}, {"status", "completed"}}}}}));
            require(spinUntil([&] {
                        const auto row = ui::NodeGraphUiAdapter(graph).threadRow(thread);
                        return row && row->resultAttention == ui::ResultAttention::FinalAnswer;
                    }),
                    "the " + initialPhase + " placeholder becomes the visible final answer while attention is pending");
        }
    }
}

void threadSwitchStagesTheCompleteReplacement(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  const auto addConversation = [&worker](std::string threadId,
                                         std::string title, std::string itemId,
                                         std::string text) {
    applyThread(worker, threadId, title);
    static_cast<void>(worker.apply(
        {DecodedMessageKind::ServerNotification,
         "turn/started",
         std::nullopt,
         {{"threadId", Value(threadId)},
          {"turn", Value(Value::Object{{"id", Value(threadId + "-turn")},
                                       {"status", Value("completed")}})}}}));
    static_cast<void>(worker.apply(
        {DecodedMessageKind::ServerNotification,
         "item/started",
         std::nullopt,
         {{"threadId", Value(threadId)},
          {"turnId", Value(threadId + "-turn")},
          {"item", Value(Value::Object{{"id", Value(std::move(itemId))},
                                       {"type", Value("agentMessage")},
                                       {"text", Value(std::move(text))}})}}}));
  };
  addConversation("staged-a", "Complete A", "a-item", "complete A card");
  addConversation("staged-b", "Hydrating B", "b-item", "partial B card");
  markThreadReady(session, worker, "staged-a");

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *heading =
      shell.findChild<QLabel *>(QStringLiteral("conversationTitle"));
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  require(spinUntil([&] {
            return threadItem(list, "staged-a") && threadItem(list, "staged-b");
          }),
          "staged-switch fixture exposes both canonical rows");
  require(selectThread(list, "staged-a"),
          "staged-switch fixture selects the complete source");
  static_cast<void>(takeQtMessages(channels));
  middle::ConversationCard *source = nullptr;
  require(spinUntil([&] {
            source = agentMessageCard(shell, "complete A card");
            return source && conversation &&
                   source->isVisibleTo(conversation->viewport()) &&
                   !conversation->structuralStagingActive() && heading &&
                   heading->text() == "Complete A";
          }),
          "the source conversation is complete before switching");

  require(selectThread(list, "staged-b"),
          "the hydrating replacement becomes the visible row selection");
  static_cast<void>(takeQtMessages(channels));
  auto *loading = conversation
                      ? conversation->findChild<QWidget *>(
                            QStringLiteral("conversationStagingOverlay"))
                      : nullptr;
  const QImage blankLoadingFrame =
      loading ? loading->grab().toImage() : QImage{};
  spin(350);
  require(conversation && loading && loading->isVisible() &&
              conversation->viewport()->childAt(
                  conversation->viewport()->rect().center()) == loading &&
              loading->grab().toImage() == blankLoadingFrame &&
              agentMessageCard(shell, "complete A card") == source &&
              !agentMessageCard(shell, "partial B card") && heading &&
              heading->text() == "Complete A",
          "a hydrating replacement immediately covers the outgoing message "
          "surface and exposes no partial provider cards or early spinner");
  require(spinUntil(
              [loading, blankLoadingFrame] {
                return loading &&
                       loading->grab().toImage() != blankLoadingFrame;
              },
              300),
          "a thread still loading after half a second shows the centered "
          "bounded spinner");

  middle::VisibleCardData duplicate{
      middle::AuthoritativeItemKey{"staged-b", "staged-b-turn", "duplicate"},
      middle::CardKind::AgentMessage,
      "staged-b",
      "staged-b-turn",
      "duplicate",
      middle::AgentMessageData{"Invalid duplicate", "final_answer"}};
  middle::ConversationSnapshot rejected;
  rejected.threadId = "staged-b";
  rejected.sections.push_back(
      {"duplicate-a", "staged-b-turn", {duplicate}, std::nullopt});
  rejected.sections.push_back(
      {"duplicate-b", "staged-b-turn", {duplicate}, std::nullopt});
  require(conversation->reconcileStaged(std::move(rejected)) ==
              middle::ConversationView::SnapshotDisposition::Admitted,
          "the invalid selected-thread snapshot is admitted for validation");
  auto *notice =
      shell.findChild<QFrame *>(QStringLiteral("conversationNoticeBar"));
  const auto noticeText = [notice] {
    const auto labels =
        notice ? notice->findChildren<QLabel *>() : QList<QLabel *>{};
    return labels.empty() ? QString{} : labels.front()->text();
  };
  require(spinUntil([&] {
              return loading && loading->isVisible() && loading->accessibleName() == QStringLiteral("Conversation unavailable") && notice &&
                     notice->isVisible() &&
                     noticeText() == QStringLiteral("Conversation data could not be "
                                                    "presented; select Reload to retry.");
          }),
          "terminal snapshot rejection stops Busy state, keeps the outgoing "
          "frame covered, and exposes one failure notice");
  // Rejection queues one immediate completion pass; measure retries after it.
  QCoreApplication::processEvents();
  const qulonglong paneCommitsAfterRejection =
      shell.property("paneCommitInvocations").toULongLong();
  spin(80);
  std::cout << "terminal rejection pane commits=" << paneCommitsAfterRejection << ':'
            << shell.property("paneCommitInvocations").toULongLong() << '\n';
  require(shell.property("paneCommitInvocations").toULongLong() ==
              paneCommitsAfterRejection,
          "terminal snapshot rejection does not start a pane retry loop");

  markThreadReady(session, worker, "staged-b");
  require(spinUntil([&] {
            return agentMessageCard(shell, "partial B card") &&
                   !agentMessageCard(shell, "complete A card") && heading &&
                   heading->text() == "Hydrating B" && loading &&
                   !loading->isVisible();
          }),
          "readiness replaces the staged surface once with the complete "
          "incoming conversation, matching heading, and no running spinner");
}

void cachedThreadSwitchCompletesWithoutProviderTraffic(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& graph = FrontendSessionTestPeer::graph(session);
    ThreadChannels& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(graph, channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    for (const std::string id : {"cached-a", "cached-b"}) {
        applyThread(worker, id, id);
        applyScrollableThreadContent(worker, id, id);
        markThreadReady(session, worker, id);
    }
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    auto* view = dynamic_cast<middle::ConversationView*>(shell.findChild<QWidget*>(QStringLiteral("conversationScroll")));
    require(spinUntil([&] {
                return threadItem(list, "cached-a") && threadItem(list, "cached-b");
            }),
            "cached-switch fixture exposes both hydrated threads");
    auto* overlay = view ? view->findChild<QWidget*>(QStringLiteral("conversationStagingOverlay")) : nullptr;
    const auto presented = [&](const std::string& id) {
        return view && overlay && view->presentedThreadId() == id && !view->structuralStagingActive() && !overlay->isVisible();
    };
    bool complete = view && overlay;
    for (const std::string id : {"cached-a", "cached-b"}) {
        require(selectThread(list, id) && spinUntil([&] {
                    return presented(id);
                }),
                "both conversations are displayed before their cached reselection");
        DecodedMessage request{DecodedMessageKind::ClientRequest,
                               "thread/items/list",
                               ProtocolRequestId("cached-items-" + id),
                               {{"threadId", Value(id)}, {"turnId", Value("scroll-turn-" + id)}}};
        {
            auto write = graph.write();
            request.requestTarget = write.find({NodeKind::Thread, id});
            write.setField(request.requestTarget, "historyHasMore", Value(true));
            static_cast<void>(write.finish());
        }
        const NodeRef target = request.requestTarget;
        static_cast<void>(worker.applyDetailed(std::move(request)));
        ui::NodeGraphUiAdapter adapter(graph);
        const auto info = adapter.conversationInfo(target);
        require(info && info->readyForDisplay && info->historyRequestPending,
                "cached readiness and pending background history coexist in authoritative state");
    }
    for (int round = 0; complete && round < 24; ++round) {
        const std::string id = round % 2 == 0 ? "cached-a" : "cached-b";
        list->setCurrentItem(threadItem(list, id));
        if (round % 3 == 0) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
            list->setCurrentItem(threadItem(list, round % 2 == 0 ? "cached-b" : "cached-a"));
            QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
            list->setCurrentItem(threadItem(list, id));
        }
        static_cast<void>(takeQtMessages(channels));
        complete = spinUntil(
            [&] {
                return presented(id);
            },
            2000);
        require(complete, "cached reselection completes without a provider notification or lingering spinner");
        const auto* loadMore = view->findChild<QPushButton*>(QStringLiteral("conversationLoadMore"));
        require(loadMore && !loadMore->isEnabled(), "displaying cached history preserves the pending Load More guard");
        if (!complete) {
            std::cerr << "cached-switch round=" << round << " presented=" << (view ? view->presentedThreadId() : "none")
                      << " stage=" << (view && view->structuralStagingActive()) << '\n';
        }
    }
}

void cachedSelectionSurvivesAQueuedProjectionRetry(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& graph = FrontendSessionTestPeer::graph(session);
    WorkerLogic worker(graph, FrontendSessionTestPeer::channels(session));
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "retry-source", "Another conversation");
    applyScrollableThreadContent(worker, "retry-source", "retry-source");
    applyThread(worker, "retry-target", "Fix CI");
    {
        auto write = graph.write();
        const auto target = write.find({NodeKind::Thread, "retry-target"});
        const auto turn = write.upsert({NodeKind::Turn, "retry-target-turn"});
        write.setParent(target, turn);
        for (int index = 0; index < 8000; ++index) {
            NodeState state;
            state.fields = {{"type", "agentMessage"}, {"text", "Cached CI activity " + std::to_string(index)}};
            const auto item = write.upsert({NodeKind::Item, "retry-target-item-" + std::to_string(index)}, std::move(state));
            write.setParent(turn, item);
        }
        static_cast<void>(write.finish());
    }
    markThreadReady(session, worker, "retry-source");
    markThreadReady(session, worker, "retry-target");
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    auto* view = dynamic_cast<middle::ConversationView*>(shell.findChild<QWidget*>(QStringLiteral("conversationScroll")));
    const bool sourceReady = spinUntil([&] {
                                 return threadItem(list, "retry-source") && threadItem(list, "retry-target");
                             }) &&
                             selectThread(list, "retry-source") && spinUntil([&] {
                                 return view && view->presentedThreadId() == "retry-source" && !view->structuralStagingActive();
                             });
    require(sourceReady, "the queued-retry fixture starts from a presented conversation");
    if (sourceReady) {
        spin(100);
        class CompletionContention final : public QObject {
        public:
            explicit CompletionContention(NodeGraph& graph, FrontendSession& session)
                : graph(graph)
                , session(session) {
            }
            bool intercepted = false;

        protected:
            bool eventFilter(QObject* watched, QEvent* event) override {
                if (watched == qApp && event->type() == QEvent::MetaCall && !intercepted) {
                    intercepted = true;
                    writer.emplace(graph.write());
                    QTimer::singleShot(0, this, [this] {
                        static_cast<void>(writer->finish());
                        writer.reset();
                        // A newer bind/rescan can start before the earlier completion's
                        // eight-millisecond retry. That retry must retain full-snapshot intent.
                        FrontendSessionTestPeer::deliverGraphChanged(session, {graph.publishedRevision(), {}, {}, true, {}, 0});
                    });
                }
                return false;
            }

        private:
            NodeGraph& graph;
            FrontendSession& session;
            std::optional<NodeGraph::WriteAccess> writer;
        } contention(graph, session);
        qApp->installEventFilter(&contention);
        require(selectThread(list, "retry-target"), "the cached target is selected once");
        const bool completed = spinUntil(
            [&] {
                return view->presentedThreadId() == "retry-target" && !view->structuralStagingActive() &&
                       view->conversationModel()->rowCount() == 8000;
            },
            3000);
        qApp->removeEventFilter(&contention);
        require(contention.intercepted, "the display completion encountered graph contention before a queued retry");
        require(completed,
                "a superseded full projection retains its snapshot intent and displays without another reselect or provider response");
        if (!completed) {
            std::cerr << "queued retry presented=" << view->presentedThreadId() << " rows=" << view->conversationModel()->rowCount()
                      << " staging=" << view->structuralStagingActive() << '\n';
        }
    }
}

void threadSwitchPreservesNestedInspectorPaging(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  const auto steps = [](std::string prefix) {
    Value::Array steps;
    steps.reserve(180);
    for (int index = 0; index < 180; ++index)
      steps.emplace_back(Value::Object{
          {"step", Value(prefix + std::to_string(index))},
          {"status", Value(index % 2 == 0 ? "completed" : "pending")}});
    return steps;
  };
  applyThread(worker, "paged-plan", "Paged plan");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("paged-plan")},
        {"turn", Value(Value::Object{{"id", Value("paged-plan-old-turn")},
                                     {"status", Value("completed")}})}}}));
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "turn/plan/updated",
                                  std::nullopt,
                                  {{"threadId", Value("paged-plan")},
                                   {"turnId", Value("paged-plan-old-turn")},
                                   {"plan", Value(steps("A step "))}}}));
  markThreadReady(session, worker, "paged-plan");

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "paged-plan"); }),
          "paginated Inspector switch fixture exposes its thread");
  require(selectThread(list, "paged-plan"),
          "paginated Inspector switch fixture selects the old incarnation");
  auto *pane = dynamic_cast<middle::InspectorPane *>(
      shell.findChild<QFrame *>(QStringLiteral("inspector")));
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  auto *rows = pane ? pane->findChild<QAbstractScrollArea *>(
                          QStringLiteral("inspectorPlanRows"))
                    : nullptr;
  const auto visibleStep = [rows](const QString &text) {
    if (!rows)
      return false;
    for (QFrame *frame : rows->findChildren<QFrame *>(
             QStringLiteral("inspectorPlanStepFrame"))) {
      QLabel *label =
          frame->findChild<QLabel *>(QStringLiteral("planStepDescription"));
      if (label && label->text() == text && !frame->isHidden() &&
          frame->geometry().intersects(rows->viewport()->rect()))
        return true;
    }
    return false;
  };
  require(spinUntil([&] {
              return rows && visibleStep(QStringLiteral("A step 0")) && rows->verticalScrollBar()->maximum() > 0;
          }),
          "the old Plan page has rendered its scroll range before scrolling");
  if (rows) {
      rows->verticalScrollBar()->setValue(rows->verticalScrollBar()->maximum());
  }
  require(spinUntil([&] { return visibleStep(QStringLiteral("A step 179")); }, 2000),
          "thread A reaches its paginated final Plan row");
  require(pane && pane->rowRequest(ui::InspectorProjection::Plan).first > 0,
          "the old incarnation retains a nonzero Plan page before replacement");

  // A same-canonical replacement lets Inspector refresh immediately while the
  // conversation still presents that canonical id. Removing this callback
  // ensures no later conversation-stage notification can mask a lost nested
  // RowViewport demand.
  if (conversation)
    conversation->setReconciliationFinishedAction({});
  NodeRef original;
  {
    auto write = graph.write();
    original = write.find({NodeKind::Thread, "paged-plan"});
    write.remove(original);
    static_cast<void>(write.finish());
  }
  NodeRef replacement;
  GraphChange recreation;
  {
    NodeState threadState;
    threadState.fields = {{"name", Value("Paged plan replacement")},
                          {"cwd", Value("/tmp")},
                          {"hydrationState", Value("ready")}};
    NodeState turnState;
    turnState.status = NodeStatus::Completed;
    turnState.fields = {{"plan", Value(steps("B step "))}};
    auto write = graph.write();
    replacement =
        write.upsert({NodeKind::Thread, "paged-plan"}, std::move(threadState));
    const NodeRef turn = write.upsert({NodeKind::Turn, "paged-plan-new-turn"},
                                      std::move(turnState));
    write.setParent(replacement, turn);
    recreation = write.finish();
  }

  const qulonglong routes = shell.property("inspectorRoutes").toULongLong();
  FrontendSessionTestPeer::deliverGraphChanged(
      session, GraphChanged{recreation.revision, {}, {}, true, {}, 0});
  require(
      original && replacement && original != replacement && rows &&
          spinUntil([&] { return rows->verticalScrollBar()->value() == 0; }),
      "the coalesced same-canonical bind resets the old Plan offset");
  require(
      spinUntil([&] {
        return visibleStep(QStringLiteral("B step 0")) &&
               shell.property("inspectorRoutes").toULongLong() > routes;
      }),
      "the nested Inspector demand loads the replacement's first Plan page");
  require(!visibleStep(QStringLiteral("A step 179")),
          "the replacement exposes no stale old-incarnation Plan renderer");
}

void inactiveThreadNeverReactivatesAStaleTurn(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "inactive-thread", "Inactive lifecycle");
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("inactive-thread")},
        {"turn", Value(Value::Object{{"id", Value("stale-turn")},
                                     {"status", Value("inProgress")}})}}}));
  auto *threadList =
      shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(threadList, "inactive-thread") != nullptr;
          }) &&
              selectThread(threadList, "inactive-thread"),
          "inactive lifecycle fixture selects its graph-backed thread");
  static_cast<void>(takeQtMessages(channels));

  QPushButton *stopButton = nullptr;
  for (QPushButton *button : shell.findChildren<QPushButton *>()) {
    if (button && button->text() == QStringLiteral("Stop")) {
      stopButton = button;
      break;
    }
  }
  require(stopButton && spinUntil([&] { return stopButton->isVisible(); }),
          "the maintained active-turn relation exposes the existing Stop "
          "control");

  NodeRef selectedThread;
  {
    auto read = FrontendSessionTestPeer::graph(session).tryRead();
    selectedThread =
        read ? read->find({NodeKind::Thread, "inactive-thread"}) : NodeRef{};
  }
  static_cast<void>(worker.threadHydration(selectedThread, "loading"));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  auto *send =
      shell.findChild<QPushButton *>(QStringLiteral("composerSendButton"));
  if (editor)
    editor->setPlainText(QStringLiteral("steer while history is loading"));
  require(spinUntil([&] {
            return send && send->text() == QStringLiteral("Steer") &&
                   send->isEnabled();
          }),
          "a controller can steer a known active turn with non-empty text "
          "while unrelated history hydration is still loading");
  if (send)
    send->click();
  const auto steeringActions = takeQtMessages(channels);
  const auto steering =
      std::ranges::find_if(steeringActions, [](const QtToWorkerMessage &entry) {
        const auto *action = std::get_if<NodeAction>(&entry);
        return action && action->kind == NodeActionKind::SubmitPrompt;
      });
  require(steering != steeringActions.end() &&
              std::get<NodeAction>(*steering).target == selectedThread &&
              std::get<NodeAction>(*steering).promptText ==
                  "steer while history is loading" &&
              editor && editor->toPlainText().isEmpty(),
          "clicking the enabled Steer control admits exactly one targeted "
          "prompt while hydration is loading");

  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "thread/status/changed",
       std::nullopt,
       {{"threadId", Value("inactive-thread")},
        {"status", Value(Value::Object{{"type", Value("idle")}})}}}));
  require(stopButton && spinUntil([&] { return !stopButton->isVisible(); }),
          "object-shaped idle status hides Stop without rediscovering the "
          "stale Running child");
  if (stopButton)
    stopButton->click();
  const auto idleActions = takeQtMessages(channels);
  require(std::ranges::none_of(
              idleActions,
              [](const QtToWorkerMessage &entry) {
                const auto *action = std::get_if<NodeAction>(&entry);
                return action && action->kind == NodeActionKind::InterruptTurn;
              }),
          "idle thread state cannot emit an interrupt for a stale turn");

  const ProtocolRequestId resumeId("inactive-resume");
  const auto resume = worker.applyDetailed(
      {DecodedMessageKind::ClientRequest, "thread/resume", resumeId, {{"threadId", "inactive-thread"}, {"excludeTurns", true}}});
  static_cast<void>(
      worker.apply({DecodedMessageKind::ClientResult,
                    "thread/resume",
                    resumeId,
                    {{"thread", Value(Value::Object{{"id", "inactive-thread"}, {"status", "idle"}, {"turns", Value(Value::Array{})}})}},
                    resume.primary}));
  markThreadReady(session, worker, "inactive-thread");
  auto* model = shell.findChild<QComboBox*>(QStringLiteral("codexModel"));
  if (editor) {
      editor->setPlainText(QStringLiteral("new task after reload"));
  }
  require(spinUntil([&] {
              return send && send->text() == QStringLiteral("Send") && send->isEnabled() && stopButton && !stopButton->isVisible() &&
                     model && model->isEnabled();
          }),
          "metadata reload leaves Send available, Stop hidden and settings enabled despite unfinished history");
  static_cast<void>(takeQtMessages(channels));
  if (send) {
      const QPointF local(send->rect().center());
      const QPointF global(send->mapToGlobal(send->rect().center()));
      QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
      QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
      QApplication::sendEvent(send, &press);
      QApplication::sendEvent(send, &release);
  }
  auto newActions = takeQtMessages(channels);
  const auto next = std::ranges::find_if(newActions, [](const QtToWorkerMessage& entry) {
      const auto* action = std::get_if<NodeAction>(&entry);
      return action && action->kind == NodeActionKind::SubmitPrompt;
  });
  require(next != newActions.end(), "Send admits the new prompt after history reload");
  if (next != newActions.end()) {
      const auto admission = worker.admitPrompt(std::move(std::get<NodeAction>(*next)));
      require(admission.command && admission.command->kind == PromptCommandKind::StartTurn,
              "the new prompt starts a turn rather than steering unfinished history");
  }

  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "turn/started",
       std::nullopt,
       {{"threadId", Value("inactive-thread")},
        {"turn", Value(Value::Object{{"id", Value("closing-turn")},
                                     {"status", Value("inProgress")}})}}}));
  require(stopButton && spinUntil([&] { return stopButton->isVisible(); }),
          "a later authoritative active turn restores Stop");
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/closed",
                                  std::nullopt,
                                  {{"threadId", Value("inactive-thread")}}}));
  require(stopButton && spinUntil([&] { return !stopButton->isVisible(); }),
          "closed lifecycle clears Stop despite retained Running history");
}

void reloadAndReconnectHydrationStayExplicit(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "rehydrate-thread", "Rehydrate me");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "rehydrate-thread"); }),
          "rehydration fixture appears in the real thread list");
  require(selectThread(list, "rehydrate-thread"),
          "rehydration fixture can be selected");
  std::vector<QtToWorkerMessage> selection = takeQtMessages(channels);
  const auto selectedHydrates =
      std::ranges::count_if(selection, [](const QtToWorkerMessage &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::Hydrate;
      });
  require(selectedHydrates == 1,
          "ordinary selection emits one non-forced hydration action");

  NodeRef original;
  {
    auto read = session.nodeGraph().tryRead();
    original =
        read ? read->find({NodeKind::Thread, "rehydrate-thread"}) : NodeRef{};
  }
  static_cast<void>(worker.threadHydration(original, "ready"));
  spin(30);
  static_cast<void>(takeQtMessages(channels));

  static_cast<void>(worker.bridgeState("test-controller", "observer", "another-controller", 1, "ready", ""));
  spin(40);
  static_cast<void>(takeQtMessages(channels));
  static_cast<void>(worker.bridgeState("test-controller", "controller", "test-controller", 1, "ready", ""));
  spin(40);
  const auto claimed = takeQtMessages(channels);
  require(std::ranges::count_if(claimed,
                                [original](const QtToWorkerMessage& message) {
                                    const auto* action = std::get_if<NodeAction>(&message);
                                    return action && action->kind == NodeActionKind::Hydrate && action->target == original;
                                }) == 1,
          "claiming control refreshes settings of the already-hydrated selected thread once");

  const QPoint menuPoint =
      list->visualItemRect(threadItem(list, "rehydrate-thread")).center();
  QMetaObject::invokeMethod(list, "customContextMenuRequested",
                            Qt::DirectConnection, Q_ARG(QPoint, menuPoint));
  spin(20);
  QAction *reload = nullptr;
  for (QMenu *menu : shell.findChildren<QMenu *>()) {
    for (QAction *action : menu->actions()) {
      if (action && action->text() == QStringLiteral("Reload")) {
        reload = action;
        break;
      }
    }
    if (reload)
      break;
  }
  if (reload)
    reload->trigger();
  const std::vector<QtToWorkerMessage> reloadMessages =
      takeQtMessages(channels);
  require(reload &&
              std::ranges::count_if(
                  reloadMessages,
                  [](const QtToWorkerMessage &message) {
                    const auto *action = std::get_if<NodeAction>(&message);
                    return action && action->kind == NodeActionKind::Reload;
                  }) == 1,
          "visible Reload emits one distinct forced-read action");

  static_cast<void>(worker.bridgeState("test-controller", "controller",
                                       "test-controller", 2, "ready",
                                       "provider replaced"));
  spin(40);
  applyThread(worker, "rehydrate-thread", "Recreated thread");
  require(spinUntil([&] {
            auto read = session.nodeGraph().tryRead();
            const NodeRef recreated =
                read ? read->find({NodeKind::Thread, "rehydrate-thread"})
                     : NodeRef{};
            return recreated && recreated != original;
          }),
          "provider reset recreates selected canonical id with a fresh node");
  spin(50);
  const std::vector<QtToWorkerMessage> rebound = takeQtMessages(channels);
  std::size_t automaticHydrates = 0;
  NodeRef automaticTarget;
  for (const QtToWorkerMessage &message : rebound) {
    const auto *action = std::get_if<NodeAction>(&message);
    if (!action || action->kind != NodeActionKind::Hydrate)
      continue;
    ++automaticHydrates;
    automaticTarget = action->target;
  }
  require(automaticHydrates == 1 && automaticTarget &&
              automaticTarget != original &&
              automaticTarget->id() ==
                  NodeId{NodeKind::Thread, "rehydrate-thread"},
          "a recreated selected thread is read once without resending prompts");
}

void connectionCapabilitiesRefreshOpenThreadActions(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "capability-thread", "Capability thread");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "capability-thread"); }),
          "the capability fixture renders its exact thread row");
  const auto openMenu = [&]() -> QMenu * {
    QTreeWidgetItem *item = threadItem(list, "capability-thread");
    if (!item)
      return nullptr;
    const QPoint point = list->visualItemRect(item).center();
    QMetaObject::invokeMethod(list, "customContextMenuRequested",
                              Qt::DirectConnection, Q_ARG(QPoint, point));
    spin(10);
    return qobject_cast<QMenu *>(QApplication::activePopupWidget());
  };
  const auto actionNamed = [](QMenu *menu, QStringView label) -> QAction * {
    if (!menu)
      return nullptr;
    for (QAction *action : menu->actions())
      if (action && action->text() == label)
        return action;
    return nullptr;
  };

  QPointer<QMenu> controllerMenu = openMenu();
  QAction *controllerRename = actionNamed(controllerMenu, u"Rename");
  const qulonglong routesBefore =
      shell.property("threadPaneRoutes").toULongLong();
  require(controllerMenu && controllerRename && controllerRename->isEnabled(),
          "controller capability enables the existing Rename action");
  static_cast<void>(worker.bridgeState("test-observer", "observer",
                                       "test-controller", 1, "ready"));
  require(spinUntil([&] {
            return (!controllerMenu || !controllerMenu->isVisible()) &&
                   shell.property("threadPaneRoutes").toULongLong() >
                       routesBefore;
          }),
          "a Connection role transition refreshes ThreadPane and closes its "
          "stale enabled menu");
  QMenu *observerMenu = openMenu();
  QAction *observerReload = actionNamed(observerMenu, u"Reload");
  QAction *observerRename = actionNamed(observerMenu, u"Rename");
  require(observerMenu && observerReload && observerReload->isEnabled() &&
              observerRename && !observerRename->isEnabled(),
          "the fresh menu derives read and control capabilities from the "
          "same Connection projection");
  if (observerMenu)
    observerMenu->close();
}

void workspaceActionsRetainPresentedAndTargetThreadOwnership(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    ShellWidget shell(session);
    shell.setStyleSheet(UiStyle::applicationStyleSheet());
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "workspace-a", "Selected workspace thread");
    applyThread(worker, "workspace-b", "Unselected workspace thread");
    {
        auto write = FrontendSessionTestPeer::graph(session).write();
        NodeState project;
        project.fields = {{"name", "Workspace project"},
                          {"roots", Value::Array{Value::Object{{"path", "/remote/root-a"}}, Value::Object{{"path", "/remote/root-b"}}}}};
        const auto group = write.upsert({NodeKind::Project, "workspace-project"}, std::move(project));
        write.relate(write.find({NodeKind::Thread, "workspace-b"}), RelationKind::ProjectMembership, group);
        for (const auto* method : {"project/list", "threadSection/list"}) {
            NodeState catalog;
            catalog.fields = {{"loaded", true}, {"unsupported", false}};
            static_cast<void>(write.upsert({NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())}, std::move(catalog)));
        }
        require(messageAdmitted(channels.sendGraphChanged(write.finish())), "workspace project roots reach the shell");
    }

    markThreadReady(session, worker, "workspace-a");
    markThreadReady(session, worker, "workspace-b");
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    require(spinUntil([&] {
                return threadItem(list, "workspace-a") && threadItem(list, "workspace-b");
            }) &&
                selectThread(list, "workspace-a"),
            "workspace action fixture selects A");
    auto* heading = shell.findChild<QAbstractButton*>(QStringLiteral("conversationWorkspace"));
    auto* editor = shell.findChild<codexui::ExpandingPromptEditor*>(QStringLiteral("upcomingPromptEditor"));
    require(spinUntil([&] {
                return heading && heading->isEnabled() && heading->accessibleName() == "Thread workspace: /tmp";
            }),
            "the presented thread exposes its confirmed workspace action");
    require(editor != nullptr, "workspace fixture exposes the live composer draft");
    if (editor) {
        editor->setPlainText(QStringLiteral("unsent composer draft"));
    }
    bool dialogTargetCorrect = false;
    const auto scheduleDialog = [&](QString target, QString proposed, bool cancel, bool refresh = false) {
        QTimer::singleShot(0, &shell, [&, target, proposed, cancel, refresh] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            auto* input = dialog ? dialog->findChild<QLineEdit*>(QStringLiteral("codexWorkspaceDirectory")) : nullptr;
            for (const auto& message : takeQtMessages(channels)) {
                if (const auto* action = std::get_if<RuntimeAction>(&message);
                    action && action->kind == RuntimeActionKind::Filesystem && !action->payload.empty()) {
                    static_cast<void>(worker.filesystemState(action->correlation, {{"pending", true}}));
                    static_cast<void>(
                        worker.filesystemState(action->correlation, {{"result", Value::Object{{"entries", Value::Array{}}}}}));
                }
            }
            spin(10);

            dialogTargetCorrect = input && std::ranges::any_of(dialog->findChildren<QLabel*>(), [&](const QLabel* label) {
                                      return label->text() == target;
                                  });
            if (input) {
                auto* roots = dialog->findChild<QComboBox*>("workspaceRoots");
                if (target == "Unselected workspace thread") {
                    require(roots && roots->count() == 2 && roots->itemText(1) == "/remote/root-b",
                            "Change workspace receives the target thread project's authoritative roots");
                    if (roots) {
                        roots->setCurrentIndex(1);
                        require(input->text() == "/remote/root-b", "choosing a server root edits only the proposed workspace");
                    }
                }
                input->setText(proposed);
            }
            if (refresh) {
                static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                                "thread/name/updated",
                                                std::nullopt,
                                                {{"threadId", "workspace-a"}, {"threadName", "Refreshed workspace thread"}}}));
                auto* title = shell.findChild<QLabel*>(QStringLiteral("conversationTitle"));
                require(spinUntil([&] {
                            return title && title->toolTip() == "Refreshed workspace thread";
                        }),
                        "the selected thread heading refreshes while its workspace dialog is open");
            }
            if (dialog) {
                if (cancel) {
                    dialog->reject();
                } else {
                    for (auto* button : dialog->findChildren<QPushButton*>()) {
                        if (button->text() == "Change workspace") {
                            button->click();
                        }
                    }
                }
            }
        });
    };
    static_cast<void>(takeQtMessages(channels));
    if (heading && heading->isEnabled()) {
        scheduleDialog("Selected workspace thread", "/cancelled", true);
        heading->setFocus();
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
        QApplication::sendEvent(heading, &press);
        QApplication::sendEvent(heading, &release);
    }
    auto messages = takeQtMessages(channels);
    require(dialogTargetCorrect && std::ranges::none_of(messages,
                                                        [](const auto& message) {
                                                            const auto* action = std::get_if<NodeAction>(&message);
                                                            return action && action->kind == NodeActionKind::ChangeWorkspace;
                                                        }),
            "heading cancellation mutates neither workspace nor outgoing actions");
    if (heading && heading->isEnabled()) {
        scheduleDialog("Selected workspace thread", "/tmp", false);
        heading->click();
    }
    messages = takeQtMessages(channels);
    require(std::ranges::none_of(messages,
                                 [](const auto& message) {
                                     const auto* action = std::get_if<NodeAction>(&message);
                                     return action && action->kind == NodeActionKind::ChangeWorkspace;
                                 }),
            "accepting an unchanged workspace emits no action");
    if (heading && heading->isEnabled()) {
        scheduleDialog("Selected workspace thread", "/remote/header-selected", false, true);
        heading->click();
    }
    messages = takeQtMessages(channels);
    require(dialogTargetCorrect && std::ranges::count_if(messages,
                                                         [](const auto& message) {
                                                             const auto* action = std::get_if<NodeAction>(&message);
                                                             return action && action->kind == NodeActionKind::ChangeWorkspace;
                                                         }) == 1,
            "accepting a changed workspace from the refreshed heading emits exactly one action");
    for (const auto& message : messages) {
        if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::ChangeWorkspace) {
            require(action->target && action->target->id().canonical == "workspace-a" &&
                        exactStringFromValue(valueMember(action->payload, "cwd")) == "/remote/header-selected",
                    "the heading action retains its original thread and authored workspace across a header refresh");
        }
    }
    require(heading->accessibleName() == "Thread workspace: /tmp" && editor && editor->toPlainText() == "unsent composer draft",
            "the header action preserves confirmed workspace and unsent input until backend confirmation");
    list->expandAll();
    list->scrollToItem(threadItem(list, "workspace-b"));
    spin(20);
    const QPoint point = list->visualItemRect(threadItem(list, "workspace-b")).center();
    QMetaObject::invokeMethod(list, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point));
    QPointer<QMenu> menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    QAction* change = nullptr;
    if (menu) {
        for (auto* action : menu->actions()) {
            if (action->text() == "Change workspace…") {
                change = action;
            }
        }
    }
    require(change && change->isEnabled(), "an unselected thread exposes the same workspace action");
    if (change && change->isEnabled()) {
        scheduleDialog("Unselected workspace thread", "/remote/selected-explicitly", false);
        change->trigger();
    }
    if (menu) {
        menu->close();
    }
    messages = takeQtMessages(channels);
    require(std::ranges::count_if(messages,
                                  [](const auto& message) {
                                      const auto* action = std::get_if<NodeAction>(&message);
                                      return action && action->kind == NodeActionKind::ChangeWorkspace;
                                  }) == 1,
            "a changed workspace emits exactly one action");
    NodeRef target;
    for (const auto& message : messages) {
        if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::ChangeWorkspace) {
            target = action->target;
            require(exactStringFromValue(valueMember(action->payload, "cwd")) == "/remote/selected-explicitly",
                    "proposed path is authored explicitly");
        }
    }
    require(dialogTargetCorrect && target && target->id().canonical == "workspace-b" &&
                heading->accessibleName() == "Thread workspace: /tmp" && (editor && editor->toPlainText() == "unsent composer draft"),
            "context action targets B without selecting it or altering A's heading and composer");
    if (target) {
        const ProtocolRequestId id("workspace-ui");
        DecodedMessage request{DecodedMessageKind::ClientRequest,
                               "thread/settings/update",
                               id,
                               {{"threadId", "workspace-b"}, {"cwd", "/remote/selected-explicitly"}}};
        request.requestTarget = target;
        const auto operation = worker.applyDetailed(std::move(request));
        static_cast<void>(worker.apply({DecodedMessageKind::ClientResult, "thread/settings/update", id, {}, operation.primary}));
        require(selectThread(list, "workspace-b") && spinUntil([&] {
                    return heading->toolTip().contains("pending") && !heading->isEnabled();
                }),
                "accepted change remains pending while showing the old confirmed workspace");
        const int minimumBefore = shell.minimumSizeHint().width();
        auto* conversation = shell.findChild<QWidget*>(QStringLiteral("conversationScroll"));
        const QRect bodyBefore = conversation ? conversation->geometry() : QRect{};
        const QString longPath = QStringLiteral("/remote/") + QStringLiteral("long-directory-α🙂/").repeated(40);
        static_cast<void>(
            worker.apply({DecodedMessageKind::ServerNotification,
                          "thread/settings/updated",
                          std::nullopt,
                          {{"threadId", "workspace-b"}, {"threadSettings", Value::Object{{"cwd", longPath.toStdString()}}}}}));
        require(spinUntil([&] {
                    return heading->isEnabled() && heading->accessibleName().contains(longPath);
                }),
                "authoritative notification confirms the target workspace");
        require(heading->toolTip().contains(longPath) && heading->text().size() < longPath.size() &&
                    shell.minimumSizeHint().width() <= minimumBefore && heading->width() <= 300,
                "long workspace paths elide without growing the window and remain accessible");
        require(conversation && conversation->geometry() == bodyBefore, "workspace confirmation does not displace conversation content");
        const QFont originalFont = shell.font();
        const QString evidence = qEnvironmentVariable("CODEXUI_WORKSPACE_CAPTURE_DIR");
        for (const int points : {10, 16}) {
            QFont font = originalFont;
            font.setPointSize(points);
            shell.setFont(font);
            for (const int width : {920, 1800}) {
                shell.resize(width, 850);
                spin(20);
                require(heading->width() <= 300 && heading->mapTo(&shell, QPoint()).x() + heading->width() <= shell.width() &&
                            heading->toolTip().contains(longPath),
                        "long workspace remains bounded at narrow/wide widths and enlarged fonts");
                if (!evidence.isEmpty()) {
                    require(shell.grab().save(evidence + QStringLiteral("/workspace-%1-%2.png").arg(points).arg(width)),
                            "workspace image is captured");
                }
            }
        }
        shell.setFont(originalFont);
        shell.resize(1500, 850);
        spin(20);
        auto* copy = shell.findChild<QToolButton*>(QStringLiteral("copyThreadWorkspace"));
        if (copy) {
            copy->click();
        }
        require(copy && QApplication::clipboard()->text() == longPath, "shared Copy action retains the full confirmed path");
        static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                        "thread/status/changed",
                                        std::nullopt,
                                        {{"threadId", "workspace-b"}, {"status", Value::Object{{"type", "active"}}}}}));
        require(spinUntil([&] {
                    return !heading->isEnabled() && heading->toolTip().contains("active turn");
                }),
                "active execution disables changes with a clear explanation");
    }
    static_cast<void>(worker.bridgeState("test-observer", "observer", "test-controller", 1, "ready"));
    require(spinUntil([&] {
                return heading && !heading->isEnabled();
            }),
            "observer cannot mutate thread workspace");
}

void subscriptionActionsKeepTheConversationVisible(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "subscription-source", "Subscription source");
    applyThread(worker, "subscription-other", "Keep selected");
    static_cast<void>(
        worker.apply({DecodedMessageKind::ServerNotification,
                      "thread/started",
                      std::nullopt,
                      {{"thread", Value::Object{{"id", "subscription-source"}, {"cwd", "/tmp"}, {"path", "/saved/source"}}}}}));
    static_cast<void>(
        worker.apply({DecodedMessageKind::ServerNotification, "thread/closed", std::nullopt, {{"threadId", "subscription-source"}}}));
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    require(spinUntil([&] {
                return threadItem(list, "subscription-source");
            }),
            "unloaded thread remains in the actual list");
    require(selectThread(list, "subscription-other"), "subscription action can target an unselected thread");
    list->expandAll();
    static_cast<void>(takeQtMessages(channels));
    const auto openAction = [&](QStringView label) {
        if (auto* popup = QApplication::activePopupWidget()) {
            popup->close();
        }
        const QPoint point = list->visualItemRect(threadItem(list, "subscription-source")).center();
        QMetaObject::invokeMethod(list, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point));
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        QAction* found = nullptr;
        if (menu) {
            for (auto* action : menu->actions()) {
                if (action->text() == label) {
                    found = action;
                }
            }
        }
        return found;
    };
    for (const auto label : {u"Resume", u"Resume with options…", u"Unsubscribe", u"Change developer instructions…"}) {
        auto* action = openAction(label);
        const bool resume = QStringView(label).startsWith(u"Resume");
        require(action && action->isEnabled() == resume, "unloaded menu offers exactly the two resume actions");
    }
    auto* resume = openAction(u"Resume");
    if (resume) {
        resume->trigger();
    }
    auto messages = takeQtMessages(channels);
    require(std::ranges::any_of(messages,
                                [](const auto& message) {
                                    const auto* action = std::get_if<NodeAction>(&message);
                                    return action && action->kind == NodeActionKind::Resume &&
                                           action->target->id().canonical == "subscription-source" && action->payload.empty();
                                }),
            "Resume submits no overrides and uses the context target");

    for (const bool cancel : {true, false}) {
        if (!cancel) {
            auto read = FrontendSessionTestPeer::graph(session).tryRead();
            const auto source = read ? read->find({NodeKind::Thread, "subscription-source"}) : NodeRef{};
            read.reset();
            static_cast<void>(worker.threadSubscription(source, "", Value::Object{{"cwd", "/retry"}}));
        }
        auto* options = openAction(u"Resume with options…");
        QTimer::singleShot(0, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            require(dialog && dialog->windowTitle() == "Resume with options", "resume reuses the options dialog");
            if (dialog) {
                require(std::ranges::any_of(dialog->findChildren<QLineEdit*>(),
                                            [&](auto* edit) {
                                                return edit->text() == (cancel ? "/tmp" : "/retry");
                                            }),
                        "resume reopens with the retained workspace after failure");
                for (auto* check : dialog->findChildren<QCheckBox*>()) {
                    if (check->text() == "Replace developer instructions") {
                        check->setChecked(true);
                    }
                }
                for (auto* edit : dialog->findChildren<QPlainTextEdit*>()) {
                    if (edit->accessibleName() == "Developer instructions") {
                        edit->setPlainText("  Revised instructions\n");
                    }
                }
                const auto evidence = qEnvironmentVariable("CODEXUI_SUBSCRIPTION_EVIDENCE");
                if (!evidence.isEmpty()) {
                    require(dialog->grab().save(evidence), "resume dialog screenshot is captured");
                }
                if (cancel) {
                    dialog->reject();
                } else {
                    dialog->accept();
                }
            }
        });
        if (options) {
            options->trigger();
        }
        messages = takeQtMessages(channels);
        const auto submitted = std::ranges::find_if(messages, [](const auto& message) {
            const auto* action = std::get_if<NodeAction>(&message);
            return action && action->kind == NodeActionKind::Resume;
        });
        require((submitted == messages.end()) == cancel, "Cancel leaves the subscription untouched");
        if (!cancel && submitted != messages.end()) {
            const auto& action = std::get<NodeAction>(*submitted);
            require(action.payload == Value::Object{{"cwd", "/retry"}, {"developerInstructions", Value("  Revised instructions\n")}},
                    "resume preserves exact developer text and omits unchanged fields");
        }
    }
    auto read = FrontendSessionTestPeer::graph(session).tryRead();
    const auto source = read ? read->find({NodeKind::Thread, "subscription-source"}) : NodeRef{};
    read.reset();
    for (const auto* method : {"fs/getMetadata", "thread/unsubscribe"}) {
        static_cast<void>(worker.threadSubscription(source, "unsubscribing", Value::Object{{"developerInstructions", "Pending"}}));
        const ProtocolRequestId id(std::string("subscription-") + method);
        DecodedMessage request{DecodedMessageKind::ClientRequest, method, id, {{"threadId", "subscription-source"}}};
        request.requestTarget = source;
        const auto pending = worker.applyDetailed(std::move(request));
        require(spinUntil([&] {
                    auto* action = openAction(u"Unsubscribe");
                    return action && action->isEnabled() && action->toolTip().contains("Cancel");
                }),
                "the pending subscription request still allows cancellation from the menu");
        const Value::Object result =
            std::string_view(method) == "fs/getMetadata" ? Value::Object{{"isFile", true}} : Value::Object{{"status", "unsubscribed"}};
        static_cast<void>(worker.apply({DecodedMessageKind::ClientResult, method, id, result, pending.primary}));
    }
    static_cast<void>(worker.threadSubscription(source, "waiting", Value::Object{{"developerInstructions", "Pending"}}));
    require(spinUntil([&] {
                auto* action = openAction(u"Unsubscribe");
                return action && action->isEnabled() && action->toolTip().contains("Cancel");
            }),
            "Unsubscribe cancels a pending instruction change");
    if (auto* popup = QApplication::activePopupWidget()) {
        popup->close();
    }
    static_cast<void>(worker.threadSubscription(source, ""));
    static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                    "thread/status/changed",
                                    std::nullopt,
                                    {{"threadId", "subscription-source"}, {"status", Value::Object{{"type", "idle"}}}}}));
    require(spinUntil([&] {
                auto* action = openAction(u"Change developer instructions…");
                return action && action->isEnabled();
            }),
            "loaded thread offers the combined instruction change");
    auto* change = openAction(u"Change developer instructions…");
    QTimer::singleShot(0, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        require(dialog && dialog->windowTitle() == "Change developer instructions", "combined action opens the existing options form");
        if (dialog) {
            dialog->accept();
        }
    });
    if (change) {
        change->trigger();
    }
    messages = takeQtMessages(channels);
    require(std::ranges::any_of(messages,
                                [](const auto& message) {
                                    const auto* action = std::get_if<NodeAction>(&message);
                                    return action && action->kind == NodeActionKind::ChangeDeveloperInstructions &&
                                           action->payload == Value::Object{{"developerInstructions", Value("")}};
                                }),
            "the combined action can explicitly clear developer instructions without unrelated overrides");
    require(list->currentItem() == threadItem(list, "subscription-other") && threadItem(list, "subscription-source"),
            "subscription options preserve selection and keep the target visible");
}

void forkActionsExposeLineageAndAdvancedOptions(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  makeReady(worker);
  applyThread(worker, "fork-parent", "Original");
  applyThread(worker, "fork-source", "Original (fork 1)");
  applyThread(worker, "existing-child", "Original (fork 1.1)");
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/started",
                                  std::nullopt,
                                  {{"thread", Value::Object{{"id", "fork-source"}, {"forkedFromId", "fork-parent"}}}}}));
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/started",
                                  std::nullopt,
                                  {{"thread", Value::Object{{"id", "existing-child"}, {"forkedFromId", "fork-source"}}}}}));
  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "turn/completed",
                                  std::nullopt,
                                  {{"threadId", "fork-source"}, {"turn", Value::Object{{"id", "completed-source-turn"}}}}}));
  auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
  require(spinUntil([&] {
              return threadItem(list, "fork-source");
          }),
          "fork fixture appears in the real thread list");
  require(selectThread(list, "fork-parent"), "a different conversation is selected before forking the child");
  list->expandAll();
  static_cast<void>(takeQtMessages(channels));

  const auto openAction = [&](QStringView label) -> QAction* {
      const QPoint point = list->visualItemRect(threadItem(list, "fork-source")).center();
      QMetaObject::invokeMethod(list, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point));
      auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
      if (!menu)
          return nullptr;
      for (QAction* action : menu->actions())
          if (action && action->text() == label)
              return action;
      return nullptr;
  };

  QAction *quick = openAction(u"Quick fork");
  require(quick && openAction(u"Fork with options…"),
          "thread context menu exposes Quick fork and Fork with options");
  if (QWidget *popup = QApplication::activePopupWidget())
    popup->close();
  quick = openAction(u"Quick fork");
  if (quick)
    quick->trigger();
  std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  const NodeAction *quickFork = nullptr;
  for (const QtToWorkerMessage &message : messages) {
    const auto *action = std::get_if<NodeAction>(&message);
    if (action && action->kind == NodeActionKind::Fork)
      quickFork = action;
  }
  const auto quickName = quickFork ? quickFork->payload.find("requestedName")
                                   : Value::Object::const_iterator{};
  require(quickFork && quickName != quickFork->payload.end() && quickFork->target->id().canonical == "fork-source" &&
              quickName->second.asString() && *quickName->second.asString() == "Original (fork 1.2)" && !quickFork->payload.contains("cwd"),
          "Quick fork sends only the correct next nested chosen name");

  bool suggestedNameVisible = false;
  bool nameDisabledForEphemeral = false;
  QAction* advanced = openAction(u"Fork with options…");
  QTimer::singleShot(0, [&] {
      auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      if (!dialog)
          return;
      const auto lineEdits = dialog->findChildren<QLineEdit*>();
      const auto plainEdits = dialog->findChildren<QPlainTextEdit*>();
      QLineEdit* workspace = nullptr;
      QLineEdit* name = nullptr;
      for (QLineEdit* edit : lineEdits) {
          if (edit->text() == QStringLiteral("/tmp"))
              workspace = edit;
          else
              name = edit;
      }
      suggestedNameVisible = name && name->text() == QStringLiteral("Original (fork 1.2)");
      if (workspace)
          workspace->setText(QStringLiteral("/adjusted-workspace"));
      if (name)
          name->setText(QStringLiteral("Chosen advanced fork"));
      if (plainEdits.size() >= 2) {
          plainEdits[0]->setPlainText(QStringLiteral("Adjusted base"));
          plainEdits[1]->setPlainText(QStringLiteral("Adjusted developer"));
      }
      if (auto* ephemeral = dialog->findChild<QCheckBox*>()) {
          ephemeral->setChecked(true);
          nameDisabledForEphemeral = name && !name->isEnabled() && name->text() == QStringLiteral("Chosen advanced fork");
      }
      dialog->accept();
  });
  if (advanced)
    advanced->trigger();
  messages = takeQtMessages(channels);
  const NodeAction *advancedFork = nullptr;
  for (const QtToWorkerMessage &message : messages) {
    const auto *action = std::get_if<NodeAction>(&message);
    if (action && action->kind == NodeActionKind::Fork)
      advancedFork = action;
  }
  const auto hasString = [&](std::string_view key, std::string_view value) {
    if (!advancedFork)
      return false;
    const auto found = advancedFork->payload.find(key);
    return found != advancedFork->payload.end() && found->second.asString() &&
           *found->second.asString() == value;
  };
  const auto ephemeral = advancedFork ? advancedFork->payload.find("ephemeral")
                                      : Value::Object::const_iterator{};
  require(advanced && suggestedNameVisible && nameDisabledForEphemeral && advancedFork &&
              advancedFork->target->id().canonical == "fork-source" && !advancedFork->payload.contains("requestedName") &&
              hasString("cwd", "/adjusted-workspace") && hasString("baseInstructions", "Adjusted base") &&
              hasString("developerInstructions", "Adjusted developer") && ephemeral != advancedFork->payload.end() &&
              ephemeral->second.asBool() && *ephemeral->second.asBool(),
          "Temporary Fork with options disables its name while retaining "
          "workspace and instruction fields");
  require(list->currentItem() == threadItem(list, "fork-parent"), "fork actions retain the selected conversation until completion");
  auto* grouping = shell.findChild<QToolButton*>(QStringLiteral("threadGroupingButton"));
  QAction* priorGrouping = nullptr;
  require(grouping && grouping->menu(), "thread grouping menu is available");
  if (grouping && grouping->menu()) {
      QMetaObject::invokeMethod(grouping->menu(), "aboutToShow", Qt::DirectConnection);
      for (auto* action : grouping->menu()->actions()) {
          if (action->isChecked()) {
              priorGrouping = action;
          }
      }
      for (auto* action : grouping->menu()->actions()) {
          if (action->text() == "Ungrouped") {
              action->trigger();
          }
      }
  }
  require(priorGrouping, "the original grouping action is retained for fixture cleanup");
  spin();
  for (const auto* status : {"active", "idle"}) {
      static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                      "thread/status/changed",
                                      std::nullopt,
                                      {{"threadId", "existing-child"}, {"status", Value::Object{{"type", status}}}}}));
      require(spinUntil([&] {
                  const auto* parent = threadItem(list, "fork-parent");
                  const auto* source = threadItem(list, "fork-source");
                  const bool active = std::string_view(status) == "active";
                  return parent && source && parent->toolTip(0).contains("Indirect activity") == active &&
                         source->toolTip(0).contains("Indirect activity") == active;
              }),
              "ungrouped status-only updates refresh activity on both fork ancestors");
  }
  if (priorGrouping) {
      priorGrouping->trigger();
  }
}

void backgroundGraphChangesDoNotRefreshSelectedConversation(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();

  const auto applyConversation = [&](std::string threadId, std::string turnId,
                                     std::string itemId, std::string message) {
    applyThread(worker, threadId, threadId);
    static_cast<void>(worker.apply(
        {DecodedMessageKind::ServerNotification,
         "turn/started",
         std::nullopt,
         {{"threadId", Value(threadId)},
          {"turn", Value(Value::Object{{"id", Value(turnId)},
                                       {"status", Value("inProgress")}})}}}));
    static_cast<void>(worker.apply(
        {DecodedMessageKind::ServerNotification,
         "item/started",
         std::nullopt,
         {{"threadId", Value(threadId)},
          {"turnId", Value(turnId)},
          {"item", Value(Value::Object{{"id", Value(itemId)},
                                       {"type", Value("agentMessage")},
                                       {"text", Value(message)}})}}}));
    markThreadReady(session, worker, threadId);
  };

  makeReady(worker);
  applyConversation("selected-thread", "selected-turn", "selected-item",
                    "Selected original");
  applyConversation("background-thread", "background-turn", "background-item",
                    "Background original");
  require(spinUntil([&] {
            auto *list =
                shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
            return threadItem(list, "selected-thread") &&
                   threadItem(list, "background-thread");
          }),
          "both selected and background graph threads reach the real shell");

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  const qulonglong selectionPaneCommits =
      shell.property("paneCommitInvocations").toULongLong();
  const qulonglong selectionInspectorRoutes =
      shell.property("inspectorRoutes").toULongLong();
  require(selectThread(list, "selected-thread"),
          "the selected conversation is bound before filtering deltas");
  static_cast<void>(takeQtMessages(channels));
  require(spinUntil([&] {
            return agentMessageCard(shell, "Selected original") != nullptr;
          }),
          "the selected conversation materializes its visible agent card");
  require(
      spinUntil([&] {
        auto *title =
            shell.findChild<QLabel *>(QStringLiteral("conversationTitle"));
        auto *view = dynamic_cast<middle::ConversationView *>(
            shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
        return title && title->text() == QStringLiteral("selected-thread") &&
               view && view->presentedThreadId() == "selected-thread" &&
               shell.property("paneCommitInvocations").toULongLong() >
                   selectionPaneCommits &&
               shell.property("inspectorRoutes").toULongLong() >
                   selectionInspectorRoutes;
      }),
      "selected pane and chrome reach their observable committed state");
  middle::ConversationCard *selectedCard =
      agentMessageCard(shell, "Selected original");
  auto *conversation = dynamic_cast<middle::ConversationView *>(
      shell.findChild<QWidget *>(QStringLiteral("conversationScroll")));
  QTreeWidgetItem *const selectedRow = threadItem(list, "selected-thread");
  QTreeWidgetItem *const backgroundRow = threadItem(list, "background-thread");
  const QPersistentModelIndex selectedRowIndex(
      list->indexFromItem(selectedRow));
  const QPersistentModelIndex backgroundRowIndex(
      list->indexFromItem(backgroundRow));
  const int selectedRowPosition = list->indexOfTopLevelItem(selectedRow);
  const int backgroundRowPosition = list->indexOfTopLevelItem(backgroundRow);

  NodeRef selectedItem;
  NodeRef selectedTurn;
  NodeRef backgroundItem;
  NodeRef selectedThread;
  {
    auto read = graph.tryRead();
    selectedThread =
        read ? read->find({NodeKind::Thread, "selected-thread"}) : NodeRef{};
    selectedItem =
        read ? read->find(scopedItemNodeId(
                   scopedTurnNodeId("selected-thread", "selected-turn"),
                   "selected-item"))
             : NodeRef{};
    selectedTurn = read ? read->parent(selectedItem) : NodeRef{};
    backgroundItem =
        read ? read->find(scopedItemNodeId(
                   scopedTurnNodeId("background-thread", "background-turn"),
                   "background-item"))
             : NodeRef{};
  }
  require(selectedThread && selectedTurn && selectedItem && backgroundItem,
          "the test resolves the selected thread and both scoped items");
  if (!selectedThread || !selectedTurn || !selectedItem || !backgroundItem ||
      !selectedCard)
    return;

  // Selection publishes the staged conversation before its frame-coalesced
  // Inspector/chrome completion. Measure unrelated graph work only after that
  // one selection transaction has reached its existing commit boundary.
  spin(40);

  const qulonglong threadRoutesBefore =
      shell.property("threadPaneRoutes").toULongLong();
  const qulonglong conversationRoutesBefore =
      shell.property("conversationRoutes").toULongLong();
  const qulonglong targetedConversationRoutesBefore =
      shell.property("targetedConversationRoutes").toULongLong();
  const qulonglong inspectorRoutesBefore =
      shell.property("inspectorRoutes").toULongLong();
  const qulonglong shellCommitsBefore =
      shell.property("shellRenderCommits").toULongLong();
  const qulonglong conversationPassesBefore =
      conversation ? conversation->property("graphRefreshPasses").toULongLong()
                   : 0;
  const qulonglong conversationGeometryBefore =
      conversation
          ? conversation->property("conversationGeometryPasses").toULongLong()
          : 0;
  const qulonglong conversationLocalGeometryBefore =
      conversation ? conversation->property("conversationLocalGeometryPasses")
                         .toULongLong()
                   : 0;

  GraphChange withheldSelectedChange;
  {
    auto write = graph.write();
    write.setField(selectedItem, "text", Value("Selected current"));
    withheldSelectedChange = write.finish();
  }

  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "item/agentMessage/delta",
                                  std::nullopt,
                                  {{"threadId", Value("background-thread")},
                                   {"turnId", Value("background-turn")},
                                   {"itemId", Value("background-item")},
                                   {"delta", Value(" delta")}}}));
  spin(60);
  const auto *afterBackground =
      std::get_if<middle::AgentMessageData>(&selectedCard->data().payload);
  require(afterBackground && afterBackground->text == "Selected original" &&
              agentMessageCard(shell, "Selected current") == nullptr &&
              shell.property("threadPaneRoutes").toULongLong() ==
                  threadRoutesBefore &&
              shell.property("conversationRoutes").toULongLong() ==
                  conversationRoutesBefore &&
              shell.property("inspectorRoutes").toULongLong() ==
                  inspectorRoutesBefore &&
              shell.property("shellRenderCommits").toULongLong() ==
                  shellCommitsBefore &&
              threadItem(list, "selected-thread") == selectedRow &&
              threadItem(list, "background-thread") == backgroundRow &&
              selectedRowIndex == list->indexFromItem(selectedRow) &&
              backgroundRowIndex == list->indexFromItem(backgroundRow) &&
              list->indexOfTopLevelItem(selectedRow) == selectedRowPosition &&
              list->indexOfTopLevelItem(backgroundRow) ==
                  backgroundRowPosition &&
              list->currentItem() == selectedRow &&
              (!conversation ||
               conversation->property("graphRefreshPasses").toULongLong() ==
                   conversationPassesBefore),
          "a background-only graph delta performs no selected conversation "
          "refresh, pane route, item replacement/reordering, or shell render");

  require(messageAdmitted(
              channels.sendGraphChanged(std::move(withheldSelectedChange))),
          "the withheld selected change is admitted for comparison");
  require(spinUntil([&] {
            const auto *agent = std::get_if<middle::AgentMessageData>(
                &selectedCard->data().payload);
            return agent && agent->text == "Selected current";
          }),
          "a selected-item graph delta refreshes the existing card");
  require(
      shell.property("conversationRoutes").toULongLong() ==
              conversationRoutesBefore + 1 &&
          shell.property("targetedConversationRoutes").toULongLong() ==
              targetedConversationRoutesBefore + 1 &&
          conversation &&
          conversation->property("graphRefreshPasses").toULongLong() >
              conversationPassesBefore &&
          conversation->property("conversationGeometryPasses").toULongLong() ==
              conversationGeometryBefore &&
          conversation->property("conversationLocalGeometryPasses")
                  .toULongLong() == conversationLocalGeometryBefore &&
          shell.property("threadPaneRoutes").toULongLong() ==
              threadRoutesBefore &&
          shell.property("inspectorRoutes").toULongLong() ==
              inspectorRoutesBefore &&
          shell.property("shellRenderCommits").toULongLong() ==
              shellCommitsBefore,
      "a selected message routes only to ConversationView and leaves thread, "
      "Inspector, and shell-chrome boundaries untouched");

  const int rowsBeforeTail =
      conversation ? conversation->conversationModel()->rowCount() : 0;
  const qulonglong structuralAppendsBefore =
      conversation->conversationModel()
          ->property("modelTailAppendCount")
          .toULongLong();
  const qulonglong modelRebuildsBefore =
      conversation ? conversation->conversationModel()
                         ->property("modelIndexRebuildCount")
                         .toULongLong()
                   : 0;
  const qulonglong sectionRebuildsBefore =
      conversation ? conversation->property("conversationSectionRangeRebuilds")
                         .toULongLong()
                   : 0;
  static_cast<void>(worker.apply(
      {DecodedMessageKind::ServerNotification,
       "item/started",
       std::nullopt,
       {{"threadId", Value("selected-thread")},
        {"turnId", Value("selected-turn")},
        {"item", Value(Value::Object{{"id", Value("selected-tail")},
                                     {"type", Value("agentMessage")},
                                     {"text", Value("Selected tail")}})}}}));
  require(spinUntil([&] {
            if (!conversation ||
                conversation->conversationModel()->rowCount() !=
                    rowsBeforeTail + 1)
              return false;
            const middle::VisibleCardData *tail =
                conversation->conversationModel()->card(rowsBeforeTail);
            return tail && tail->itemId == "selected-tail";
          }),
          "one canonical selected-thread tail item reaches the item view");
  require(
      conversation->conversationModel()
                  ->property("modelTailAppendCount")
                  .toULongLong() == structuralAppendsBefore + 1 &&
          conversation->conversationModel()
                  ->property("modelIndexRebuildCount")
                  .toULongLong() == modelRebuildsBefore &&
          conversation->property("conversationSectionRangeRebuilds")
                  .toULongLong() == sectionRebuildsBefore &&
          shell.property("threadPaneRoutes").toULongLong() ==
              threadRoutesBefore &&
          shell.property("inspectorRoutes").toULongLong() ==
              inspectorRoutesBefore &&
          shell.property("shellRenderCommits").toULongLong() ==
              shellCommitsBefore,
      "one canonical tail insertion uses the bounded structural path without "
      "reindexing history or waking unrelated panes");

  const qulonglong targetedThreadRoutesBefore =
      shell.property("targetedThreadPaneRoutes").toULongLong();
  GraphChange rowChange;
  {
    auto write = graph.write();
    write.setField(selectedThread, "cwd", Value("/tmp/targeted-row"));
    rowChange = write.finish();
  }
  require(messageAdmitted(channels.sendGraphChanged(std::move(rowChange))),
          "the exact thread-row change is admitted");
  require(spinUntil([&] {
            QTreeWidgetItem *item = threadItem(list, "selected-thread");
            return item && item->toolTip(0).contains(
                               QStringLiteral("/tmp/targeted-row"));
          }),
          "the exact displayed thread row receives its changed workspace");
  require(
      shell.property("targetedThreadPaneRoutes").toULongLong() ==
              targetedThreadRoutesBefore + 1 &&
          threadItem(list, "selected-thread") == selectedRow &&
          selectedRowIndex == list->indexFromItem(selectedRow) &&
          list->indexOfTopLevelItem(selectedRow) == selectedRowPosition &&
          list->currentItem() == selectedRow &&
          conversation->property("conversationGeometryPasses").toULongLong() ==
              conversationGeometryBefore,
      "a non-sort thread field patches only its row without topology or "
      "conversation geometry work");

  static_cast<void>(takeQtMessages(channels));
  NodeRef localPrompt;
  GraphChange localPromptChange;
  {
    auto write = graph.write();
    NodeState local;
    local.status = NodeStatus::Pending;
    local.fields = {{"id", Value("local-materialization")},
                    {"type", Value("localPrompt")},
                    {"text", Value("Materialize me")},
                    {"submissionId", Value(std::uint64_t{808})},
                    {"dispatchState", Value("awaitingMaterialization")},
                    {"local", Value(true)}};
    localPrompt = write.upsert({NodeKind::Item, "local-materialization"},
                               std::move(local));
    write.setParent(selectedTurn, localPrompt);
    write.relate(selectedThread, RelationKind::PendingPrompt, localPrompt);
    localPromptChange = write.finish();
  }
  require(
      messageAdmitted(channels.sendGraphChanged(std::move(localPromptChange))),
      "the local materialization row is admitted to Qt");
  const std::string localKey = middle::stableKey(middle::LocalPromptKey{808});
  require(spinUntil([&] {
            return conversation->conversationModel()
                ->indexForStableKey(localKey)
                .isValid();
          }),
          "the local prompt reaches its stable conversation row");
  middle::ConversationCard *localCard = nullptr;
  for (middle::ConversationCard *card :
       conversation->findChildren<middle::ConversationCard *>())
    if (middle::stableKey(card->data().key) == localKey)
      localCard = card;
  const int materializationRowsBefore =
      conversation->conversationModel()->rowCount();
  const qulonglong promptSectionRebuildsBefore =
      conversation->property("conversationSectionRangeRebuilds").toULongLong();

  NodeRef authoritativePrompt;
  GraphChange materializationChange;
  {
    auto write = graph.write();
    NodeState authoritative;
    authoritative.status = NodeStatus::Completed;
    authoritative.fields = {{"id", Value("provider-materialization")},
                            {"type", Value("userMessage")},
                            {"text", Value("Materialize me")},
                            {"localSubmissionId", Value(std::uint64_t{808})}};
    authoritativePrompt = write.upsert(
        {NodeKind::Item, "provider-materialization"}, std::move(authoritative));
    write.setParent(selectedTurn, authoritativePrompt);
    write.relate(authoritativePrompt, RelationKind::PromptMaterialization,
                 localPrompt);
    materializationChange = write.finish();
  }
  require(messageAdmitted(
              channels.sendGraphChanged(std::move(materializationChange))),
          "the authoritative prompt materialization is admitted to Qt");
  require(spinUntil([&] {
            const QModelIndex index =
                conversation->conversationModel()->indexForStableKey(localKey);
            const middle::VisibleCardData *card =
                conversation->conversationModel()->card(index.row());
            return index.isValid() && card &&
                   card->kind == middle::CardKind::UserMessage &&
                   card->target == authoritativePrompt;
          }),
          "the authoritative prompt morphs the exact local row");
  const std::vector<QtToWorkerMessage> materializationActions =
      takeQtMessages(channels);
  const bool exactAcknowledgement =
      std::ranges::count_if(materializationActions, [&](const auto &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::PromptMaterialized &&
               action->target == localPrompt;
      }) == 1;
  require(
      exactAcknowledgement &&
          conversation->conversationModel()->rowCount() ==
              materializationRowsBefore &&
          conversation->property("conversationSectionRangeRebuilds")
                  .toULongLong() == promptSectionRebuildsBefore &&
          (!localCard || middle::stableKey(localCard->data().key) == localKey),
      "prompt materialization targets one stable row and exact acknowledgement "
      "without structural reconciliation");

  const qulonglong retirementResetsBefore = conversation->conversationModel()
                                                ->property("modelResetCount")
                                                .toULongLong();
  const qulonglong retirementRemovalsBefore =
      conversation->conversationModel()
          ->property("modelExactRemoveCount")
          .toULongLong();
  const qulonglong retirementRoutesBefore =
      shell.property("targetedConversationRoutes").toULongLong();
  GraphChange promptRetirement;
  {
    auto write = graph.write();
    write.remove(localPrompt);
    promptRetirement = write.finish();
  }
  require(
      messageAdmitted(channels.sendGraphChanged(std::move(promptRetirement))),
      "the acknowledged prompt retirement is admitted to Qt");
  require(spinUntil([&] {
            const QModelIndex index =
                conversation->conversationModel()->indexForStableKey(localKey);
            const middle::VisibleCardData *card =
                conversation->conversationModel()->card(index.row());
            return index.isValid() && card &&
                   card->target == authoritativePrompt &&
                   shell.property("targetedConversationRoutes").toULongLong() ==
                       retirementRoutesBefore + 1;
          }),
          "retiring the prompt preserves its authoritative row as an exact "
          "structural no-op");
  require(conversation->conversationModel()
                      ->property("modelResetCount")
                      .toULongLong() == retirementResetsBefore &&
              conversation->conversationModel()
                      ->property("modelExactRemoveCount")
                      .toULongLong() == retirementRemovalsBefore,
          "prompt retirement neither resets nor removes the authoritative "
          "conversation row");

  NodeRef insertedItem;
  const qulonglong exactInsertsBefore = conversation->conversationModel()
                                            ->property("modelExactInsertCount")
                                            .toULongLong();
  const qulonglong exactMovesBefore = conversation->conversationModel()
                                          ->property("modelExactMoveCount")
                                          .toULongLong();
  const qulonglong structuralResetsBefore = conversation->conversationModel()
                                                ->property("modelResetCount")
                                                .toULongLong();
  GraphChange middleInsertion;
  {
    auto write = graph.write();
    NodeState inserted;
    inserted.status = NodeStatus::Running;
    inserted.fields = {{"id", Value("middle-structural-item")},
                       {"type", Value("agentMessage")},
                       {"text", Value("Middle structural item")}};
    insertedItem = write.upsert({NodeKind::Item, "middle-structural-item"},
                                std::move(inserted));
    write.setParent(selectedTurn, insertedItem);
    write.replaceChildren(selectedTurn,
                          std::array<NodeRef, 3>{selectedItem, insertedItem,
                                                 authoritativePrompt});
    middleInsertion = write.finish();
  }
  require(
      messageAdmitted(channels.sendGraphChanged(std::move(middleInsertion))),
      "a canonical middle insertion is admitted to Qt");
  const bool insertedExactly = spinUntil([&] {
    return conversation->conversationModel()
                   ->indexForTarget(insertedItem)
                   .row() == 1 &&
           conversation->conversationModel()
                   ->property("modelExactInsertCount")
                   .toULongLong() == exactInsertsBefore + 1 &&
           conversation->conversationModel()
                   ->property("modelExactMoveCount")
                   .toULongLong() == exactMovesBefore;
  });
  require(insertedExactly,
          "the graph middle insertion reaches its exact model row");

  GraphChange rowMove;
  {
    auto write = graph.write();
    write.replaceChildren(
        selectedTurn, std::array<NodeRef, 3>{selectedItem, authoritativePrompt,
                                             insertedItem});
    rowMove = write.finish();
  }
  require(messageAdmitted(channels.sendGraphChanged(std::move(rowMove))),
          "a canonical row reorder is admitted to Qt");
  const bool movedExactly = spinUntil([&] {
    return conversation->conversationModel()
                   ->indexForTarget(insertedItem)
                   .row() == 2 &&
           conversation->conversationModel()
                   ->property("modelExactMoveCount")
                   .toULongLong() == exactMovesBefore + 1;
  });
  require(movedExactly, "the graph reorder reaches the exact moved model row");
  require(conversation->conversationModel()
                  ->property("modelResetCount")
                  .toULongLong() == structuralResetsBefore,
          "middle insertion and movement use no conversation model reset");

  NodeRef coalescedFirst;
  NodeRef coalescedSecond;
  GraphChange firstCoalescedInsertion;
  GraphChange secondCoalescedInsertion;
  {
    auto write = graph.write();
    NodeState state;
    state.status = NodeStatus::Running;
    state.fields = {{"id", Value("coalesced-first")},
                    {"type", Value("agentMessage")},
                    {"text", Value("Coalesced first")}};
    coalescedFirst =
        write.upsert({NodeKind::Item, "coalesced-first"}, std::move(state));
    write.setParent(selectedTurn, coalescedFirst);
    write.replaceChildren(selectedTurn, std::array<NodeRef, 4>{
                                            selectedItem, coalescedFirst,
                                            authoritativePrompt, insertedItem});
    firstCoalescedInsertion = write.finish();
  }
  {
    auto write = graph.write();
    NodeState state;
    state.status = NodeStatus::Running;
    state.fields = {{"id", Value("coalesced-second")},
                    {"type", Value("agentMessage")},
                    {"text", Value("Coalesced second")}};
    coalescedSecond =
        write.upsert({NodeKind::Item, "coalesced-second"}, std::move(state));
    write.setParent(selectedTurn, coalescedSecond);
    write.replaceChildren(
        selectedTurn,
        std::array<NodeRef, 5>{selectedItem, coalescedSecond, coalescedFirst,
                               authoritativePrompt, insertedItem});
    secondCoalescedInsertion = write.finish();
  }
  require(messageAdmitted(
              channels.sendGraphChanged(std::move(firstCoalescedInsertion))) &&
              messageAdmitted(channels.sendGraphChanged(
                  std::move(secondCoalescedInsertion))),
          "two structural transactions queue before one presentation commit");
  require(spinUntil([&] {
            return conversation->conversationModel()
                           ->indexForTarget(coalescedSecond)
                           .row() == 1 &&
                   conversation->conversationModel()
                           ->indexForTarget(coalescedFirst)
                           .row() == 2;
          }) &&
              conversation->conversationModel()
                      ->property("modelExactInsertCount")
                      .toULongLong() == exactInsertsBefore + 3 &&
              conversation->conversationModel()
                      ->property("modelResetCount")
                      .toULongLong() == structuralResetsBefore,
          "coalesced structural identities retain exact final order without a "
          "snapshot fallback or model reset");

  ui::NodeGraphUiAdapter adapter(graph);
  auto divergent = adapter.conversation(selectedThread);
  const middle::CardKey canonicalFirstKey = middle::AuthoritativeItemKey{
      "selected-thread", "selected-turn", "coalesced-first"};
  bool divergenceInjected = false;
  if (divergent) {
    for (middle::TurnSection &section : divergent->sections) {
      for (middle::VisibleCardData &card : section.cards) {
        if (card.target != coalescedFirst)
          continue;
        card.target = backgroundItem;
        divergenceInjected = true;
      }
    }
  }
  const QModelIndex divergentIndex =
      conversation->conversationModel()->indexForStableKey(
          middle::stableKey(canonicalFirstKey));
  require(divergent && divergenceInjected &&
              conversation->reconcile(*divergent) ==
                  middle::ConversationView::ReconciliationResult::Changed &&
              divergentIndex.isValid() &&
              conversation->conversationModel()
                      ->card(divergentIndex.row())
                      ->target == backgroundItem,
          "the incremental-rejection fixture diverges one authoritative "
          "target without changing graph authority");
  if (!divergent || !divergenceInjected)
    return;

  const qulonglong fallbackStageStartsBefore =
      conversation->property("structuralStageStarts").toULongLong();
  const qulonglong fallbackTargetedRoutesBefore =
      shell.property("targetedConversationRoutes").toULongLong();
  const qulonglong fallbackRoutesBefore =
      shell.property("conversationRoutes").toULongLong();
  GraphChange rejectedIncremental;
  {
    auto write = graph.write();
    write.replaceChildren(
        selectedTurn,
        std::array<NodeRef, 5>{selectedItem, coalescedFirst, coalescedSecond,
                               authoritativePrompt, insertedItem});
    rejectedIncremental = write.finish();
  }
  require(messageAdmitted(
              channels.sendGraphChanged(std::move(rejectedIncremental))),
          "the structurally divergent graph change is admitted to Qt");
  require(
      spinUntil([&] {
        const QModelIndex first =
            conversation->conversationModel()->indexForStableKey(
                middle::stableKey(canonicalFirstKey));
        const QModelIndex second =
            conversation->conversationModel()->indexForTarget(coalescedSecond);
        const middle::VisibleCardData *card =
            conversation->conversationModel()->card(first.row());
        return first.isValid() && second.isValid() && first.row() == 1 &&
               second.row() == 2 && card && card->target == coalescedFirst &&
               !conversation->structuralStagingActive();
      }),
      "one authoritative replacement repairs a rejected incremental "
      "transaction");
  require(conversation->property("structuralStageStarts").toULongLong() ==
                  fallbackStageStartsBefore + 1 &&
              shell.property("targetedConversationRoutes").toULongLong() ==
                  fallbackTargetedRoutesBefore &&
              shell.property("conversationRoutes").toULongLong() ==
                  fallbackRoutesBefore + 1,
          "incremental rejection performs one full replacement and is not "
          "counted as a targeted commit");
  const qulonglong paneCommitsAfterFallback =
      shell.property("paneCommitInvocations").toULongLong();
  spin(80);
  require(shell.property("paneCommitInvocations").toULongLong() ==
              paneCommitsAfterFallback,
          "incremental rejection does not enter a pane retry loop");

  QPointer<QWidget> removedWidget = selectedCard;
  const qulonglong exactRemovalsBefore = conversation->conversationModel()
                                             ->property("modelExactRemoveCount")
                                             .toULongLong();
  const qulonglong removalResetsBefore = conversation->conversationModel()
                                             ->property("modelResetCount")
                                             .toULongLong();
  GraphChange removal;
  {
    auto write = graph.write();
    NodeState state = *write.state(selectedItem);
    state.fields.erase("protocolThreadId");
    state.fields.erase("threadId");
    write.replaceState(selectedItem, std::move(state));
    write.remove(selectedItem);
    removal = write.finish();
  }
  GraphChange backgroundWithRemoval{
      removal.revision, {backgroundItem}, std::move(removal.removed)};
  require(messageAdmitted(
              channels.sendGraphChanged(std::move(backgroundWithRemoval))),
          "the background notification carrying a removed ref is admitted");
  require(spinUntil([&] {
            return removedWidget.isNull() &&
                   conversation->conversationModel()
                           ->property("modelExactRemoveCount")
                           .toULongLong() == exactRemovalsBefore + 1;
          }),
          "removed refs always remove matching selected widgets even when "
          "the change needs no structural refresh");
  require(conversation->conversationModel()
                  ->property("modelResetCount")
                  .toULongLong() == removalResetsBefore,
          "an exact selected-row removal does not reset the conversation");
}

bool selectProjectGrouping(ShellWidget& shell) {
    auto* grouping = shell.findChild<QToolButton*>(QStringLiteral("threadGroupingButton"));
    bool selected = false;
    if (grouping && grouping->menu() && spinUntil([&] {
            return grouping->text() != QStringLiteral("Groups unavailable");
        })) {
        for (auto* action : grouping->menu()->actions()) {
            if (action->text() == QStringLiteral("Projects → Sections")) {
                action->trigger();
                selected = true;
            }
        }
    }
    return selected;
}

void groupedStatusNotificationsRefreshAncestors(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    auto& graph = FrontendSessionTestPeer::graph(session);
    WorkerLogic worker(graph, channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    GraphChange initial;
    {
        auto write = graph.write();
        const auto entity = [&](NodeKind kind, const std::string& id, Value::Object fields) {
            NodeState state;
            state.fields = std::move(fields);
            return write.upsert({kind, id}, std::move(state));
        };
        const auto project = entity(NodeKind::Project, "status-notify-project", {{"name", "Project"}});
        const auto section = entity(NodeKind::ThreadSection, "status-notify-section", {{"name", "Section"}});
        const auto thread = entity(NodeKind::Thread, "status-notify-thread", {{"name", "Member"}});
        write.setStatus(thread, NodeStatus::NotLoaded);
        write.relate(thread, RelationKind::ProjectMembership, project);
        write.relate(thread, RelationKind::SectionMembership, section);
        for (const auto* method : {"project/list", "threadSection/list"}) {
            static_cast<void>(
                entity(NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object()), {{"loaded", true}, {"hasMore", false}}));
        }
        initial = write.finish();
    }
    require(messageAdmitted(channels.sendGraphChanged(std::move(initial))), "group status fixture reaches the shell");
    auto* tree = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    require(selectProjectGrouping(shell), "status fixture explicitly selects the project grouping");
    require(spinUntil([&] {
                return threadItem(tree, "status-notify-project") && threadItem(tree, "status-notify-section");
            }),
            "the requested project grouping is rendered before status transitions");
    auto* project = threadItem(tree, "status-notify-project");
    auto* section = threadItem(tree, "status-notify-section");
    for (const auto& [status, description] :
         {std::pair{"idle", "loaded"}, std::pair{"active", "active"}, std::pair{"idle", "loaded"}, std::pair{"notLoaded", "not loaded"}}) {
        static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                        "thread/status/changed",
                                        std::nullopt,
                                        {{"threadId", "status-notify-thread"}, {"status", Value::Object{{"type", status}}}}}));
        require(spinUntil([&] {
                    const QString expected = QStringLiteral("Threads: ") + QString::fromLatin1(description);
                    return threadItem(tree, "status-notify-project") == project && threadItem(tree, "status-notify-section") == section &&
                           project && section && project->toolTip(0).contains(expected) && section->toolTip(0).contains(expected);
                }),
                "status-only protocol notifications update both ancestor circles without replacing rows");
        if (const auto path = qEnvironmentVariable("CODEXUI_STATUS_SCREENSHOT_DIR"); !path.isEmpty()) {
            tree->expandAll();
            QApplication::processEvents();
            require(shell.grab().save(path + "/shell-status-" + QString::fromLatin1(status) + ".png"),
                    "full-shell group status evidence saved");
        }
    }
}

void projectGapResizingUsesTheRealShell(Configuration& configuration) {
    const auto originalFont = QApplication::font();
    const auto originalStyle = qApp->styleSheet();
    for (const int points : {10, 16}) {
        for (const int width : {1500, 1800}) {
            const std::string projectPrefix = "resize-shell-" + std::to_string(points) + "-" + std::to_string(width) + "-project-";
            FrontendSession session(configuration);
            auto& channels = FrontendSessionTestPeer::channels(session);
            auto& graph = FrontendSessionTestPeer::graph(session);
            WorkerLogic worker(graph, channels);
            ShellWidget shell(session);
            auto font = shell.font();
            font.setPointSize(points);
            qApp->setFont(font);
            shell.setFont(font);
            shell.setStyleSheet(UiStyle::applicationStyleSheet());
            shell.resize(width, 1000);
            shell.show();
            makeReady(worker);
            GraphChange initial;
            NodeRef changingThread;
            {
                auto write = graph.write();
                const auto entity = [&](NodeKind kind, const std::string& id, Value::Object fields) {
                    NodeState state;
                    state.fields = std::move(fields);
                    return write.upsert({kind, id}, std::move(state));
                };
                for (int group = 0; group < 2; ++group) {
                    const auto id = projectPrefix + std::to_string(group);
                    const auto project = entity(NodeKind::Project, id, {{"name", "Project " + std::to_string(group)}});
                    for (int row = 0; row < 14; ++row) {
                        const auto thread =
                            entity(NodeKind::Thread, id + "-" + std::to_string(row), {{"name", "Thread " + std::to_string(row)}});
                        write.relate(thread, RelationKind::ProjectMembership, project);
                        changingThread = thread;
                    }
                }
                for (const auto* method : {"project/list", "threadSection/list"}) {
                    static_cast<void>(entity(
                        NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object()), {{"loaded", true}, {"hasMore", false}}));
                }
                initial = write.finish();
            }
            require(messageAdmitted(channels.sendGraphChanged(std::move(initial))), "resize fixture reaches the actual shell");
            require(selectProjectGrouping(shell), "resize shell uses project grouping");
            auto* tree = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
            const bool ready = spinUntil([&] {
                return threadItem(tree, projectPrefix + "0") && threadItem(tree, projectPrefix + "1");
            });
            require(ready, "both resize projects are rendered through graph projection");
            if (ready) {
                tree->expandAll();
                spin();
                // Rows can arrive before the outer splitter handles its layout
                // request. Measure the settled shell, before starting the drag.
                QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                auto* upper = threadItem(tree, projectPrefix + "0");
                auto* below = threadItem(tree, projectPrefix + "1");
                const QRect original = tree->visualItemRect(upper);
                const QRect following = tree->visualItemRect(below);
                const QPoint origin = tree->viewport()->mapToGlobal(QPoint(tree->viewport()->width() / 2, original.bottom()));
                const auto pointer = [&](QEvent::Type type, int delta, Qt::MouseButton button, Qt::MouseButtons buttons) {
                    const QPoint global = origin + QPoint(0, delta);
                    const QPoint local = tree->viewport()->mapFromGlobal(global);
                    QMouseEvent event(type, QPointF(local), QPointF(local), QPointF(global), button, buttons, Qt::NoModifier);
                    QApplication::sendEvent(tree->viewport(), &event);
                    spin();
                };
                const auto capture = [&](const QString& state) {
                    const auto path = qEnvironmentVariable("CODEXUI_RESIZE_SCREENSHOT_DIR");
                    if (!path.isEmpty()) {
                        require(shell.grab().save(path + "/shell-resize-" + QString::number(width) + "-font-" + QString::number(points) +
                                                  "-dpr-" + QString::number(shell.devicePixelRatioF()) + "-" + state + ".png"),
                                "full-shell resize evidence saved");
                    }
                };
                capture("before");
                pointer(QEvent::MouseButtonPress, 0, Qt::LeftButton, Qt::LeftButton);
                pointer(QEvent::MouseMove, -37, Qt::NoButton, Qt::LeftButton);
                capture("during");
                GraphChange update;
                {
                    auto write = graph.write();
                    write.setField(changingThread, "name", "Updated during resize");
                    update = write.finish();
                }
                require(messageAdmitted(channels.sendGraphChanged(std::move(update))),
                        "incoming thread update is delivered during the drag");
                spin();
                pointer(QEvent::MouseMove, 28, Qt::NoButton, Qt::LeftButton);
                pointer(QEvent::MouseButtonRelease, 28, Qt::LeftButton, Qt::NoButton);
                require(tree->visualItemRect(upper) == QRect(original.topLeft(), original.size() + QSize(0, 28)) &&
                            tree->visualItemRect(below) == following.translated(0, 28),
                        "real-shell graph updates preserve the drag's upper-only geometry transaction");
                capture("after");
            }
        }
    }
    qApp->setFont(originalFont);
    qApp->setStyleSheet(originalStyle);
}

void promptSubmissionResumesFollowing(Configuration& configuration) {
    for (int scenario = 0; scenario < 3; ++scenario) {
        FrontendSession session(configuration);
        auto& channels = FrontendSessionTestPeer::channels(session);
        WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
        ShellWidget shell(session);
        shell.resize(1100, 720);
        shell.show();
        makeReady(worker);
        applyThread(worker, "submit-scroll");
        applyScrollableThreadContent(worker, "submit-scroll", "history");
        markThreadReady(session, worker, "submit-scroll");
        if (scenario > 0) {
            static_cast<void>(
                worker.apply({DecodedMessageKind::ServerNotification,
                              "turn/started",
                              {},
                              {{"threadId", "submit-scroll"}, {"turn", Value::Object{{"id", "active"}, {"status", "inProgress"}}}}}));
        }
        auto* list = shell.findChild<QTreeWidget*>("threadList");
        auto* view = shell.findChild<middle::ConversationView*>("conversationScroll");
        auto* editor = shell.findChild<codexui::ExpandingPromptEditor*>("upcomingPromptEditor");
        auto* send = shell.findChild<QPushButton*>("composerSendButton");
        require(spinUntil([&] {
                    return threadItem(list, "submit-scroll") != nullptr;
                }) &&
                    selectThread(list, "submit-scroll") && spinUntil([&] {
                        return view && view->presentedThreadId() == "submit-scroll" && !view->structuralStagingActive() &&
                               view->verticalScrollBar()->maximum() > 100;
                    }),
                "submission scrolling starts from a real populated shell");
        if (view && editor && send) {
            view->verticalScrollBar()->triggerAction(QAbstractSlider::SliderToMinimum);
            editor->setPlainText(scenario == 0 ? "New task" : "Steering instruction");
            editor->setFocus();
            require(spinUntil([&] {
                        return view->mode() == middle::ConversationView::Mode::Paused && send->isEnabled();
                    }),
                    "reading earlier content pauses following before submission");
            if (scenario == 2) {
                view->beginThreadSelection("submit-scroll");
            }
            static_cast<void>(takeQtMessages(channels));
            if (scenario == 1) {
                send->click();
            } else {
                QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(editor, &enter);
            }
            require(editor->toPlainText().isEmpty() && editor->hasFocus() && view->isAtBottom() &&
                        view->mode() == middle::ConversationView::Mode::Following,
                    "Send and Steer resume the bottom without taking composer focus, including during loading");
            auto actions = takeQtMessages(channels);
            auto action = std::ranges::find_if(actions, [](const auto& message) {
                const auto* node = std::get_if<NodeAction>(&message);
                return node && node->kind == NodeActionKind::SubmitPrompt;
            });
            require(action != actions.end(), "the real submit control admits its prompt");
            if (action != actions.end()) {
                auto transition = worker.admitPrompt(std::move(std::get<NodeAction>(*action)));
                require(transition.command &&
                            transition.command->kind == (scenario == 0 ? PromptCommandKind::StartTurn : PromptCommandKind::SteerTurn),
                        "scrolling preserves the authoritative new-turn versus steering decision");
            }
            if (scenario == 2) {
                ui::NodeGraphUiAdapter adapter(FrontendSessionTestPeer::graph(session));
                NodeRef thread;
                {
                    auto read = FrontendSessionTestPeer::graph(session).tryRead();
                    thread = read ? read->find({NodeKind::Thread, "submit-scroll"}) : NodeRef{};
                }
                if (auto snapshot = adapter.conversation(thread)) {
                    static_cast<void>(view->reconcileStaged(std::move(*snapshot)));
                }
            }
            require(spinUntil([&] {
                        return !view->structuralStagingActive() &&
                               localPromptCard(shell, scenario == 0 ? "New task" : "Steering instruction") && view->isAtBottom();
                    }),
                    "optimistic prompt insertion and deferred layout keep the submitted message at the bottom");
            view->verticalScrollBar()->triggerAction(QAbstractSlider::SliderToMinimum);
            const auto previous = view->verticalScrollBar()->value();
            editor->setPlainText("Cannot send as observer");
            static_cast<void>(worker.bridgeState("test-controller", "observer", "other", 1, "ready"));
            require(spinUntil([&] {
                        return !send->isEnabled();
                    }),
                    "observer submission is disabled");
            QKeyEvent rejected(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QApplication::sendEvent(editor, &rejected);
            require(editor->toPlainText() == "Cannot send as observer" && view->verticalScrollBar()->value() == previous &&
                        view->mode() == middle::ConversationView::Mode::Paused,
                    "rejected submission preserves the draft and reading position");
        }
    }
}

void inspectionAcknowledgementsRequireVisibleResultInput(Configuration& configuration) {
    const QString originalStyle = qApp->styleSheet();
    qApp->setStyleSheet(UiStyle::applicationStyleSheet());
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    auto& graph = FrontendSessionTestPeer::graph(session);
    WorkerLogic worker(graph, channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "inspection-a");
    applyThread(worker, "inspection-b");
    markThreadReady(session, worker, "inspection-a");
    markThreadReady(session, worker, "inspection-b");
    auto* tree = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    require(spinUntil([&] {
                return threadItem(tree, "inspection-a") && threadItem(tree, "inspection-b");
            }),
            "inspection threads reach the actual shell");
    auto* view = shell.findChild<middle::ConversationView*>(QStringLiteral("conversationScroll"));
    auto* editor = shell.findChild<codexui::ExpandingPromptEditor*>(QStringLiteral("upcomingPromptEditor"));
    const auto acknowledge = [&] {
        for (const auto& message : takeQtMessages(channels)) {
            if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::InspectThread) {
                static_cast<void>(worker.inspectThread(action->target));
            }
        }
        spin();
    };
    const auto pending = [&] {
        return threadItem(tree, "inspection-b")->toolTip(0).contains("not yet inspected");
    };
    const auto capture = [&](const char* state) {
        const auto directory = qEnvironmentVariable("CODEXUI_INSPECTION_SCREENSHOT_DIR");
        if (!directory.isEmpty()) {
            require(shell.grab().save(directory + "/shell-" + state + "-dpr-" + QString::number(shell.devicePixelRatioF()) + ".png"),
                    "inspection transition evidence saved");
        }
    };
    const auto finish =
        [&](const std::string& turnId, const std::string& outcome = "completed", bool finalAnswer = true, bool command = false,
            std::string delivery = {}) {
            static_cast<void>(
                worker.apply({DecodedMessageKind::ServerNotification,
                              "turn/started",
                              {},
                              {{"threadId", "inspection-b"}, {"turn", Value::Object{{"id", turnId}, {"status", "inProgress"}}}}}));
            static_cast<void>(worker.apply(
                {DecodedMessageKind::ServerNotification,
                 "item/completed",
                 {},
                 {{"threadId", "inspection-b"},
                  {"turnId", turnId},
                  {"item",
                   Value::Object{{"id", "prompt"},
                                 {"type", "userMessage"},
                                 {"content", Value::Array{Value::Object{{"type", "text"}, {"text", std::string(12000, 'W')}}}}}}}}));
            static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                            "item/completed",
                                            {},
                                            {{"threadId", "inspection-b"},
                                             {"turnId", turnId},
                                             {"item",
                                              command ? Value::Object{{"id", "answer"},
                                                                      {"type", "commandExecution"},
                                                                      {"command", "printf failed"},
                                                                      {"aggregatedOutput", "Failed command result " + turnId},
                                                                      {"status", "failed"}}
                                                      : Value::Object{{"id", "answer"},
                                                                      {"type", "agentMessage"},
                                                                      {"phase", finalAnswer ? "final_answer" : "commentary"},
                                                                      {"delivery", std::move(delivery)},
                                                                      {"text", "Final result " + turnId}}}}}));
            static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                            "turn/completed",
                                            {},
                                            {{"threadId", "inspection-b"}, {"turn", Value::Object{{"id", turnId}, {"status", outcome}}}}}));
            static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                            "thread/status/changed",
                                            {},
                                            {{"threadId", "inspection-b"}, {"status", Value::Object{{"type", "idle"}}}}}));
            NodeRef answer;
            {
                auto read = graph.tryRead();
                answer = read->find(scopedItemNodeId(scopedTurnNodeId("inspection-b", turnId), "answer"));
            }
            return answer;
        };
    const auto click = [&](QWidget* target, const QPoint& position) {
        const QPoint global = target->mapToGlobal(position);
        QMouseEvent press(QEvent::MouseButtonPress,
                          QPointF(position),
                          QPointF(position),
                          QPointF(global),
                          Qt::LeftButton,
                          Qt::LeftButton,
                          Qt::NoModifier);
        QApplication::sendEvent(target, &press);
        QMouseEvent release(QEvent::MouseButtonRelease,
                            QPointF(position),
                            QPointF(position),
                            QPointF(global),
                            Qt::LeftButton,
                            Qt::NoButton,
                            Qt::NoModifier);
        QApplication::sendEvent(target, &release);
        acknowledge();
    };
    require(selectThread(tree, "inspection-a"), "the first conversation is selected");
    auto answer = finish("background");
    require(spinUntil(pending), "background completion raises attention");
    require(selectThread(tree, "inspection-b"), "the result thread can be selected");
    acknowledge();
    require(spinUntil([&] {
                return view->isCardContentVisible(answer);
            }) &&
                pending(),
            "selection and visible rendering alone preserve pink");
    QEvent activation(QEvent::WindowActivate);
    QApplication::sendEvent(&shell, &activation);
    view->setFocus();
    const QPoint position = view->viewport()->rect().center();
    QMouseEvent move(QEvent::MouseMove,
                     QPointF(position),
                     QPointF(position),
                     QPointF(view->viewport()->mapToGlobal(position)),
                     Qt::NoButton,
                     Qt::NoButton,
                     Qt::NoModifier);
    QApplication::sendEvent(view->viewport(), &move);
    acknowledge();
    require(pending(), "window activation, focus and pointer movement do not acknowledge");
    click(tree->viewport(), tree->visualItemRect(threadItem(tree, "inspection-b")).center());
    require(pending(), "the thread-selection click cannot acknowledge its answer");
    capture("pink");
    click(view->viewport(), position);
    require(spinUntil([&] {
                return !pending();
            }),
            "a conversation click with visible final content clears pink");
    capture("green");
    answer = finish("foreground");
    require(spinUntil([&] {
                return pending() && view->isCardContentVisible(answer);
            }),
            "a new foreground completion raises pink again");
    view->verticalScrollBar()->setValue(0);
    spin();
    require(!view->isCardContentVisible(answer) && pending(), "programmatic scrolling does not acknowledge the result");
    QKeyEvent key(QEvent::KeyPress, Qt::Key_X, Qt::NoModifier, "x");
    QApplication::sendEvent(editor, &key);
    acknowledge();
    require(pending() && editor->toPlainText() == "x", "typing while the final answer is offscreen preserves pink and input");
    capture("offscreen");
    const auto wheel = [&] {
        QWheelEvent event(QPointF(position),
                          QPointF(view->viewport()->mapToGlobal(position)),
                          {},
                          QPoint(0, -120000),
                          Qt::NoButton,
                          Qt::NoModifier,
                          Qt::NoScrollPhase,
                          false);
        QApplication::sendEvent(view->viewport(), &event);
        acknowledge();
    };
    view->followLatest();
    require(spinUntil([&] {
                return view->isCardContentVisible(answer);
            }) &&
                pending(),
            "revealing the final answer programmatically preserves pink");
    wheel();
    require(spinUntil([&] {
                return !pending();
            }),
            "wheel input while final content is visible clears pink");
    view->followLatest();
    answer = finish("collapsed");
    require(spinUntil([&] {
                return pending() && view->isCardContentVisible(answer);
            }),
            "the next result is presented");
    auto* card = agentMessageCard(shell, "Final result collapsed");
    require(card != nullptr, "the final answer uses the actual card renderer");
    if (card) {
        card->setCollapsed(true);
        spin();
        QApplication::sendEvent(editor, &key);
        acknowledge();
        require(pending() && !view->isCardContentVisible(answer), "a collapsed answer is not acknowledged by composer input");
        card->setCollapsed(false);
        view->followLatest();
        require(spinUntil([&] {
                    return view->isCardContentVisible(answer);
                }),
                "expanded final content becomes visible again");
        const QFont original = qApp->font();
        QFont enlarged = original;
        enlarged.setPointSizeF(original.pointSizeF() * 1.5);
        qApp->setFont(enlarged);
        shell.resize(1000, 700);
        view->followLatest();
        spin();
        require(spinUntil([&] {
                    return view->isCardContentVisible(answer);
                }),
                "narrow final content settles before input");
        capture("narrow-pink");
        QApplication::sendEvent(editor, &key);
        acknowledge();
        require(spinUntil([&] {
                    return !pending();
                }),
                "typing with visible final content clears pink at narrow width and enlarged font");
        capture("narrow-green");
        qApp->setFont(original);
    }
    require(selectThread(tree, "inspection-a"), "the UI can leave the inspected result");
    static_cast<void>(
        worker.apply({DecodedMessageKind::ServerNotification,
                      "turn/completed",
                      {},
                      {{"threadId", "inspection-b"}, {"turn", Value::Object{{"id", "collapsed"}, {"status", "completed"}}}}}));
    spin();
    require(!pending(), "duplicate completion after navigation does not recreate attention");
    require(selectThread(tree, "inspection-b") && spinUntil([&] {
                return view->presentedThreadId() == "inspection-b" && !view->structuralStagingActive();
            }),
            "failure acknowledgment uses the presented selected conversation");
    std::cout << "inspection before failure presented=" << view->presentedThreadId() << " staging=" << view->structuralStagingActive()
              << '\n';
    for (const bool command : {false, true}) {
        const std::string id = command ? "failed-command" : "failed-without-final";
        answer = finish(id, "failed", false, command);
        view->followLatest();
        const bool failurePresented = spinUntil(
            [&] {
                return pending() && view->isCardContentVisible(answer);
            },
            5000);
        std::cout << "inspection failure command=" << command << " presented=" << view->presentedThreadId()
                  << " staging=" << view->structuralStagingActive() << " pending=" << pending()
                  << " content_visible=" << view->isCardContentVisible(answer) << " scroll=" << view->verticalScrollBar()->value() << '/'
                  << view->verticalScrollBar()->maximum() << " mode=" << static_cast<int>(view->mode()) << '\n';
        require(failurePresented, "failure content without a final answer is presented and awaiting inspection");
        QApplication::sendEvent(&shell, &activation);
        view->setFocus();
        QApplication::sendEvent(view->viewport(), &move);
        acknowledge();
        click(tree->viewport(), tree->visualItemRect(threadItem(tree, "inspection-b")).center());
        require(pending(), "focus, pointer movement and selection preserve failed-result attention");
        view->verticalScrollBar()->setValue(0);
        spin();
        QApplication::sendEvent(editor, &key);
        acknowledge();
        require(pending() && !view->isCardContentVisible(answer), "offscreen failed content cannot be acknowledged");
        view->followLatest();
        require(spinUntil([&] {
                    return view->isCardContentVisible(answer);
                }) &&
                    pending(),
                "revealing failed content programmatically does not acknowledge it");
        capture(command ? "failed-command-red" : "failure-red");
        if (command) {
            wheel();
        } else {
            auto* failedCard = agentMessageCard(shell, "Final result " + id);
            require(failedCard, "failed update uses the ordinary card renderer");
            if (failedCard) {
                failedCard->setCollapsed(true);
                spin();
                QApplication::sendEvent(editor, &key);
                acknowledge();
                require(pending() && !view->isCardContentVisible(answer), "collapsed failed content cannot be acknowledged");
                failedCard->setCollapsed(false);
                view->followLatest();
                require(spinUntil([&] {
                            return view->isCardContentVisible(answer);
                        }),
                        "failed content can be revealed again");
            }
            click(view->viewport(), position);
        }
        require(spinUntil([&] {
                    return !pending();
                }),
                "deliberate input acknowledges failure without a final answer");
        capture(command ? "failed-command-green" : "failure-green");
        static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                        "turn/completed",
                                        {},
                                        {{"threadId", "inspection-b"}, {"turn", Value::Object{{"id", id}, {"status", "failed"}}}}}));
        spin();
        require(!pending(), "duplicate failed completion does not recreate attention");
    }
    answer = finish("failed-with-final", "failed");
    view->followLatest();
    require(spinUntil([&] {
                return pending() && view->isCardContentVisible(answer);
            }),
            "failure can also contain a final answer");
    QApplication::sendEvent(editor, &key);
    acknowledge();
    require(spinUntil([&] {
                return !pending();
            }),
            "composer typing acknowledges visible failed final content");
    answer = finish("async-delivery", "completed", true, false, "async");
    view->followLatest();
    require(spinUntil([&] {
                return pending() && view->isCardContentVisible(answer);
            }),
            "async text remains visible on a completed turn");
    QApplication::sendEvent(editor, &key);
    acknowledge();
    require(pending(), "reading an interim answer does not acknowledge the turn's final result");
    qApp->setStyleSheet(originalStyle);
}

void saturatedInspectionPreservesIndependentResults(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    auto& graph = FrontendSessionTestPeer::graph(session);
    WorkerLogic worker(graph, channels);
    const auto finish = [&](const std::string& threadId, const std::string& turnId) {
        static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                        "turn/completed",
                                        {},
                                        {{"threadId", threadId}, {"turn", Value::Object{{"id", turnId}, {"status", "completed"}}}}}));
        auto read = graph.tryRead();
        return read->find(scopedTurnNodeId(threadId, turnId));
    };
    const NodeRef first = finish("inspection-queue-a", "first");
    const NodeRef second = finish("inspection-queue-b", "second");
    for (std::size_t index = 0; index < ThreadChannels::QtToWorkerCapacity - 1; ++index) {
        NodeAction fill{first, NodeActionKind::Hydrate};
        require(deliveryGuaranteed(channels.sendNodeAction(fill)), "inspection fixture fills the ordinary mailbox capacity");
    }
    session.acknowledgeInspection(first);
    session.acknowledgeInspection(second);
    session.acknowledgeInspection(first);
    static_cast<void>(takeQtMessages(channels));
    FrontendSessionTestPeer::drainWorkerMessages(session);
    const auto messages = takeQtMessages(channels);
    require(messages.size() == 2, "saturation retains each independently inspected result and deduplicates the same result");
    const NodeRef newer = finish("inspection-queue-a", "newer");
    for (const auto& message : messages) {
        const auto* action = std::get_if<NodeAction>(&message);
        require(action && action->kind == NodeActionKind::InspectThread && (action->target == first || action->target == second),
                "inspection retains exact completed-turn identity");
        if (action) {
            static_cast<void>(worker.inspectThread(action->target));
        }
    }
    {
        auto read = graph.tryRead();
        const auto firstThread = read->find({NodeKind::Thread, "inspection-queue-a"});
        const auto secondThread = read->find({NodeKind::Thread, "inspection-queue-b"});
        require(exactStringFromValue(valueMember(*read->state(firstThread), "uninspectedResult")) == newer->id().canonical &&
                    !valueMember(*read->state(secondThread), "uninspectedResult"),
                "delayed old inspection preserves a newer result while acknowledging the independent thread");
    }
    static_cast<void>(worker.inspectThread(newer));
    {
        auto read = graph.tryRead();
        const auto thread = read->find({NodeKind::Thread, "inspection-queue-a"});
        require(!valueMember(*read->state(thread), "uninspectedResult"), "the exact newer result can be acknowledged");
    }
}

void optimisticDraftUsesOneTypedCreateAction(Configuration& configuration, bool grouped = false, bool multipleRoots = false) {
    FrontendSession session(configuration);
    ThreadChannels& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    AnimationDurationStyle normalMotion(100);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    if (grouped) {
        {
            auto write = FrontendSessionTestPeer::graph(session).write();
            for (const std::string method : {"project/list", "threadSection/list"}) {
                NodeState catalog;
                catalog.fields = {{"loaded", Value(true)}, {"unsupported", Value(false)}};
                static_cast<void>(
                    write.upsert({NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())}, std::move(catalog)));
            }
            static_cast<void>(write.finish());
        }
        for (const std::string method : {"project/list", "threadSection/list"}) {
            const ProtocolRequestId id("group-draft-" + method);
            const auto request = worker.applyDetailed({DecodedMessageKind::ClientRequest, method, id, {}});
            Value::Array data;
            if (method == "project/list")
                data.emplace_back(Value::Object{
                    {"id", Value("openwrt")}, {"name", Value("OpenWRT")}, {"roots", Value::Array{Value::Object{{"path", Value("/tmp")}}}}});
            if (method == "project/list" && multipleRoots) {
                data.front() =
                    Value::Object{{"id", "openwrt"},
                                  {"name", "OpenWRT"},
                                  {"roots", Value::Array{Value::Object{{"path", "/tmp"}}, Value::Object{{"path", "/remote/second-root"}}}}};
            }
            static_cast<void>(
                worker.apply({DecodedMessageKind::ClientResult, method, id, {{"data", Value(std::move(data))}}, request.primary}));
        }
    }
    spin(40);

    const QString chosenName = QStringLiteral("Chosen UI name");
    auto* newThread = shell.findChild<QPushButton*>(QStringLiteral("threadNewButton"));
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    if (list)
        list->setStyle(&normalMotion);
    bool inheritedCorrectly = false;
    QTimer::singleShot(0, &shell, [&, chosenName] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            for (auto* label : dialog->findChildren<QLabel*>()) {
                if (label->text() == "Workspace") {
                    auto* workspace = qobject_cast<QLineEdit*>(label->buddy());
                    inheritedCorrectly = workspace && workspace->text() == (grouped && !multipleRoots ? "/tmp" : "");
                    if (!inheritedCorrectly) {
                        std::cerr << "Creation defaults: grouped=" << grouped << " multipleRoots=" << multipleRoots
                                  << " observed=" << (workspace ? workspace->text().toStdString() : "<missing>") << '\n';
                    }
                    if (workspace) {
                        workspace->setText("/remote/explicit-creation-workspace");
                    }
                }
            }
            for (QLineEdit* editor : dialog->findChildren<QLineEdit*>()) {
                if (editor->placeholderText() == QStringLiteral("Optional thread name")) {
                    editor->setText(chosenName);
                }
            }
            for (auto* button : dialog->findChildren<QPushButton*>()) {
                if (button->text() == "Continue") {
                    button->click();
                }
            }
        }
    });
    require(newThread != nullptr, "the existing New thread control is available");
    if (!newThread)
        return;
    if (grouped) {
        require(selectProjectGrouping(shell), "grouped creation explicitly selects project grouping");
        require(spinUntil([&] {
                    return threadItem(list, "openwrt") != nullptr;
                }),
                "the project grouping is rendered before creation");
        QTreeWidgetItem* project = threadItem(list, "openwrt");
        require(project != nullptr, "the OpenWRT project is visible before draft creation");
        if (!project)
            return;
        QMetaObject::invokeMethod(
            list, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, list->visualItemRect(project).center()));
        QPointer<QMenu> menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        QAction* createHere = nullptr;
        if (menu)
            for (QAction* action : menu->actions())
                if (action->text() == QStringLiteral("New thread here…"))
                    createHere = action;
        require(createHere && createHere->isEnabled(), "the project exposes New thread here");
        if (!createHere)
            return;
        createHere->trigger();
        if (menu)
            menu->close();
    } else {
        newThread->click();
    }
    require(inheritedCorrectly, "creation inherits one project root; standalone and multiple-root creation require an explicit choice");
    spin(40);

    auto* approval = shell.findChild<QComboBox*>(QStringLiteral("codexApproval"));
    if (approval)
        approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
    QTreeWidgetItem* draft = threadItem(list, "draft:new-thread");
    QTreeWidgetItem* const stableDraft = draft;
    const auto staysInProject = [&] {
        return !grouped || (stableDraft && stableDraft->parent() == threadItem(list, "openwrt"));
    };
    require(staysInProject(), "New thread here displays its draft inside OpenWRT immediately");
    auto* threadAnimation = shell.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
    require(draft && list->currentItem() == draft && approval && approval->currentData() == QStringLiteral("never") &&
                threadAccessibleText(list, draft, QAccessible::Name) == chosenName && threadAnimation && threadAnimation->isActive(),
            "dialog Continue selects the named optimistic draft and starts its "
            "animation before the first prompt");

    static_cast<void>(worker.connectionSettings({{"selected", Value("unix")}, {"endpoint", Value("local")}}));
    spin(40);
    require(draft && list->currentItem() == draft && staysInProject(), "an unrelated shared-graph change preserves draft selection");

    auto* editor = shell.findChild<codexui::ExpandingPromptEditor*>(QStringLiteral("upcomingPromptEditor"));
    const QString promptText = QStringLiteral("first exact draft prompt");
    require(submit(editor, promptText), "the optimistic draft submits through the real composer");
    std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
    RuntimeAction create;
    std::size_t creates = 0;
    for (QtToWorkerMessage& message : messages) {
        if (auto* action = std::get_if<RuntimeAction>(&message); action && action->kind == RuntimeActionKind::CreateThread) {
            create = std::move(*action);
            ++creates;
        }
    }
    const auto threadStart = create.payload.find("threadStart");
    const auto turnStart = create.payload.find("turnStart");
    const Value::Object* threadOptions = threadStart == create.payload.end() ? nullptr : threadStart->second.asObject();
    const Value::Object* turnOptions = turnStart == create.payload.end() ? nullptr : turnStart->second.asObject();
    require(creates == 1 && create.promptText == promptText.toStdString() && threadOptions && turnOptions &&
                exactStringFromValue(valueMember(*threadOptions, "cwd")) == "/remote/explicit-creation-workspace" &&
                !turnOptions->contains("cwd") &&
                (!grouped || (threadOptions->contains("projectId") && threadOptions->at("projectId").asString() &&
                              *threadOptions->at("projectId").asString() == "openwrt")) &&
                threadOptions->contains("approvalPolicy") && threadOptions->at("approvalPolicy").asString() &&
                *threadOptions->at("approvalPolicy").asString() == "never" && turnOptions->contains("approvalPolicy") &&
                turnOptions->at("approvalPolicy").asString() && *turnOptions->at("approvalPolicy").asString() == "never",
            "the draft emits one typed CreateThread with exact authored start "
            "options");

    PromptTransition transition = worker.admitFirstPrompt(std::move(create), std::nullopt, QDateTime::currentMSecsSinceEpoch());
    require(transition.command && transition.command->kind == PromptCommandKind::CreateThread,
            "worker admission creates the local thread/turn/prompt graph atomically");
    const NodeRef graphDraft = transition.command ? transition.command->thread : NodeRef{};
    require(spinUntil([&] {
                return graphDraft && list && list->currentItem() == stableDraft && staysInProject() && approval &&
                       approval->currentData() == QStringLiteral("never") &&
                       list->currentItem()->data(0, Qt::UserRole).toString().toStdString() == graphDraft->id().canonical &&
                       localPromptCard(shell, promptText.toStdString()) &&
                       threadAccessibleText(list, stableDraft, QAccessible::Name) == chosenName && threadAnimation->isActive();
            }),
            "the same optimistic row and chosen name hand off to the shared graph "
            "draft without stopping its animation");

    if (!transition.command)
        return;
    const NodeRef localPrompt = transition.command->localPrompt;
    const ProtocolRequestId id("draft-thread-start");
    const auto request = worker.applyDetailed({DecodedMessageKind::ClientRequest, "thread/start", id, {}});
    Value::Object created{{"id", "created-thread"}, {"name", chosenName.toStdString()}};
    if (grouped) {
        created.emplace("projectId", "openwrt");
    }
    require(worker.completeCreatedThread(
                {DecodedMessageKind::ClientResult, "thread/start", id, {{"thread", Value(std::move(created))}}, request.primary},
                *transition.command,
                "created-thread") == ChannelSendStatus::Accepted,
            "the worker attaches the accepted canonical thread exactly once");
    require(spinUntil(
                [&] {
                    return threadItem(list, "created-thread") == stableDraft && staysInProject() && approval &&
                           approval->currentData() == QStringLiteral("never") && list->currentItem() == stableDraft &&
                           threadAccessibleText(list, stableDraft, QAccessible::Name) == chosenName && threadAnimation->isActive();
                },
                3000),
            "the same graph-owned row and chosen name survive canonical "
            "attachment with one continuous animation");

    static_cast<void>(worker.completePrompt(localPrompt, true, {}, "created-turn"));
    middle::ConversationCard* acceptedCard = nullptr;
    QTimer* acceptedAnimation = nullptr;
    require(spinUntil(
                [&] {
                    acceptedCard = localPromptCard(shell, promptText.toStdString());
                    acceptedAnimation = acceptedCard ? acceptedCard->findChild<QTimer*>(QStringLiteral("pendingAnimationTimer")) : nullptr;
                    return threadItem(list, "created-thread") == stableDraft && acceptedCard && acceptedAnimation &&
                           acceptedAnimation->isActive() && threadAnimation->isActive() &&
                           threadAccessibleText(list, stableDraft, QAccessible::Name) == chosenName;
                },
                3000),
            "the exact prompt result updates the canonical row without "
            "replacing its widget item or chosen name, and preserves pending "
            "feedback");
    static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                    "item/started",
                                    std::nullopt,
                                    {{"threadId", "created-thread"},
                                     {"turnId", "created-turn"},
                                     {"item",
                                      Value::Object{{"id", "created-user"},
                                                    {"type", "userMessage"},
                                                    {"text", promptText.toStdString()},
                                                    {"clientId", transition.command->clientUserMessageId}}}}}));
    require(spinUntil([&] {
                return acceptedCard && acceptedAnimation && acceptedCard->data().kind == middle::CardKind::UserMessage &&
                       !acceptedAnimation->isActive() && !threadAnimation->isActive() && threadItem(list, "created-thread") == stableDraft;
            }),
            "authoritative first prompt stops feedback while retaining both widgets");
}

void emptyOptimisticDraftIsAbandonedOnThreadSelection(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "existing-after-empty-draft", "Existing thread");
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  require(newThread && list,
          "empty-draft abandonment fixture exposes the thread controls");
  if (!newThread || !list)
    return;
  newThread->click();
  require(spinUntil([&] {
            return threadItem(list, "draft:new-thread") == list->currentItem();
          }),
          "an empty local New Thread draft starts as the selected row");

  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  static_cast<void>(takeQtMessages(channels));
  bool visiblySelectedDuringContention = false;
  bool submittedWrongDestination = false;
  {
    auto write = FrontendSessionTestPeer::graph(session).write();
    QTreeWidgetItem *existing = threadItem(list, "existing-after-empty-draft");
    if (existing)
      list->setCurrentItem(existing);
    spin(24);
    visiblySelectedDuringContention = list->currentItem() == existing;
    static_cast<void>(submit(editor, QStringLiteral("must not create")));
    for (const QtToWorkerMessage &message : takeQtMessages(channels)) {
      if (const auto *runtime = std::get_if<RuntimeAction>(&message))
        submittedWrongDestination |=
            runtime->kind == RuntimeActionKind::CreateThread;
      if (const auto *node = std::get_if<NodeAction>(&message))
        submittedWrongDestination |= node->kind == NodeActionKind::SubmitPrompt;
    }
    static_cast<void>(write.finish());
  }
  require(visiblySelectedDuringContention && !submittedWrongDestination,
          "a visibly selected graph row cannot submit the abandoned draft or "
          "another thread while exact binding is contended");
  require(spinUntil([&] {
            return list->currentItem() ==
                       threadItem(list, "existing-after-empty-draft") &&
                   !threadItem(list, "draft:new-thread");
          }),
          "the retrying exact selection binds the still-visible real row and "
          "abandons its draft");

  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  newThread->click();
  require(spinUntil([&] {
            return threadItem(list, "draft:new-thread") == list->currentItem();
          }),
          "abandonment clears creation state so a later New Thread can start");
}

void contendedUserSelectionKeepsTheLatestVisibleRow(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "selection-a", "Selection A");
  applyThread(worker, "selection-b", "Selection B");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(list, "selection-a") &&
                   threadItem(list, "selection-b");
          }),
          "the contended-selection fixture renders both exact rows");
  nodegraph::NodeRef first;
  nodegraph::NodeRef second;
  {
    auto read = FrontendSessionTestPeer::graph(session).tryRead();
    if (read) {
      first = read->find({NodeKind::Thread, "selection-a"});
      second = read->find({NodeKind::Thread, "selection-b"});
    }
  }
  static_cast<void>(takeQtMessages(channels));
  {
    auto write = FrontendSessionTestPeer::graph(session).write();
    if (QTreeWidgetItem *item = threadItem(list, "selection-a"))
      list->setCurrentItem(item);
    spin(24);
    static_cast<void>(write.finish());
  }
  if (QTreeWidgetItem *item = threadItem(list, "selection-b"))
    list->setCurrentItem(item);
  spin(50);

  middle::ThreadPane *threadPane = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>()) {
    threadPane = dynamic_cast<middle::ThreadPane *>(widget);
    if (threadPane)
      break;
  }
  std::size_t firstHydrates = 0;
  std::size_t secondHydrates = 0;
  const bool latestSelection = spinUntil([&] {
      for (const QtToWorkerMessage& message : takeQtMessages(channels)) {
          const auto* action = std::get_if<NodeAction>(&message);
          if (action && action->kind == NodeActionKind::Hydrate) {
              firstHydrates += action->target == first;
              secondHydrates += action->target == second;
          }
      }
      const auto visible = threadPane ? threadPane->visiblySelectedThread() : std::nullopt;
      return first && second && visible && visible->target == second && list->currentItem() == threadItem(list, "selection-b") &&
             firstHydrates == 0 && secondHydrates == 1;
  });
  if (!latestSelection) {
      const auto visible = threadPane ? threadPane->visiblySelectedThread() : std::nullopt;
      std::cerr << "SELECTION_FACTS firstHydrates=" << firstHydrates << " secondHydrates=" << secondHydrates
                << " firstLive=" << static_cast<bool>(first) << " secondLive=" << static_cast<bool>(second)
                << " visibleSecond=" << (visible && visible->target == second)
                << " currentSecond=" << (list->currentItem() == threadItem(list, "selection-b")) << '\n';
  }
  require(latestSelection,
          "an older contended selection retry cannot replace the newer "
          "visible exact selection");
}

void secondNewThreadIsGuardedWhileCreationIsInFlight(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  require(newThread && list && editor,
          "in-flight creation fixture exposes New Thread and the composer");
  if (!newThread || !list || !editor)
    return;
  newThread->click();
  require(spinUntil([&] {
            QTreeWidgetItem *draft = threadItem(list, "draft:new-thread");
            return draft && draft == list->currentItem() && draft->isSelected();
          }) &&
              submit(editor, QStringLiteral("one creation in flight")),
          "the first new-thread action is admitted from its optimistic row");
  QTreeWidgetItem *const stableDraft = threadItem(list, "draft:new-thread");
  if (!stableDraft)
    return;

  std::optional<RuntimeAction> create;
  for (QtToWorkerMessage &message : takeQtMessages(channels)) {
    if (auto *action = std::get_if<RuntimeAction>(&message);
        action && action->kind == RuntimeActionKind::CreateThread)
      create = std::move(*action);
  }
  require(create.has_value(),
          "the first submission emits one worker-owned creation action");
  if (!create)
    return;

  bool secondDialogOpened = false;
  QTimer::singleShot(0, &shell, [&secondDialogOpened] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
      secondDialogOpened = true;
      dialog->accept();
    }
  });
  newThread->click();
  spin(30);
  require(!secondDialogOpened &&
              threadItem(list, "draft:new-thread") == list->currentItem(),
          "New Thread does not replace the correlation or optimistic row "
          "while creation is in flight");

  PromptTransition transition = worker.admitFirstPrompt(std::move(*create));
  require(transition.command && spinUntil([&] {
            return threadItem(list,
                              transition.command->thread->id().canonical) !=
                   nullptr;
          }),
          "the original in-flight correlation still promotes its exact "
          "optimistic row after a guarded second click");
  if (!transition.command)
    return;
  const std::string localThreadId = transition.command->thread->id().canonical;
  require(threadItem(list, localThreadId) == stableDraft,
          "graph admission replaced the pre-admission thread item");
  static_cast<void>(worker.failPrompt(transition.command->localPrompt,
                                      "thread creation failed"));
  spin(40);
  QTimer *animation =
      shell.findChild<QTimer *>(QStringLiteral("optimisticThreadAnimation"));
  require(threadItem(list, localThreadId) == stableDraft,
          "graph-owned creation failure replaced its thread row");
  require(spinUntil([&] {
              return threadAccessibleText(list, stableDraft, QAccessible::Description).contains(QStringLiteral("failed"));
          }),
          "graph-owned creation failure was not exposed accessibly");
  require(animation && !animation->isActive(),
          "graph-owned creation failure did not stop pending feedback");
}

void providerResetKeepsInFlightCreationGuard(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  require(newThread && list && editor,
          "provider-reset creation fixture exposes the authored draft UI");
  if (!newThread || !list || !editor)
    return;
  newThread->click();
  require(submit(editor, QStringLiteral("creation survives reset")),
          "the provider-reset fixture admits one creation action");
  QTreeWidgetItem *const stableDraft = threadItem(list, "draft:new-thread");
  const bool createQueued =
      std::ranges::any_of(takeQtMessages(channels), [](const auto &message) {
        const auto *action = std::get_if<RuntimeAction>(&message);
        return action && action->kind == RuntimeActionKind::CreateThread;
      });
  static_cast<void>(worker.bridgeState("test-controller", "controller",
                                       "test-controller", 2, "ready",
                                       "provider changed during admission"));
  spin(30);

  bool secondDialogOpened = false;
  QTimer::singleShot(0, &shell, [&secondDialogOpened] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
      secondDialogOpened = true;
      dialog->reject();
    }
  });
  newThread->click();
  spin(20);
  require(createQueued && stableDraft && !secondDialogOpened &&
              threadItem(list, "draft:new-thread") == stableDraft,
          "provider replacement cannot discard an admitted creation's "
          "correlation or permit a competing draft");
}

void optimisticCreationDoesNotOverrideLaterNavigation(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "navigation-thread", "Chosen after creation");
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  if (!newThread)
    return;
  newThread->click();
  spin(30);

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  QTreeWidgetItem *const draft = threadItem(list, "draft:new-thread");
  auto *approval =
      shell.findChild<QComboBox *>(QStringLiteral("codexApproval"));
  if (approval)
    approval->setCurrentIndex(approval->findData(QStringLiteral("untrusted")));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  require(draft && approval &&
              approval->currentData() == QStringLiteral("untrusted") &&
              submit(editor, QStringLiteral("create in background")),
          "navigation race admits the selected optimistic draft");
  std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  std::optional<RuntimeAction> create;
  for (QtToWorkerMessage &message : messages) {
    if (auto *action = std::get_if<RuntimeAction>(&message);
        action && action->kind == RuntimeActionKind::CreateThread)
      create = std::move(*action);
  }
  require(create.has_value() && selectThread(list, "navigation-thread"),
          "the user navigates away before worker creation effects arrive");
  if (!create)
    return;

  PromptTransition transition = worker.admitFirstPrompt(std::move(*create));
  spin(50);
  require(transition.command &&
              list->currentItem() == threadItem(list, "navigation-thread") &&
              threadItem(list, transition.command->thread->id().canonical) ==
                  draft,
          "the delayed local handoff promotes its row without stealing the "
          "newer selection");
  if (!transition.command)
    return;

  const NodeRef localPrompt = transition.command->localPrompt;
  const ProtocolRequestId creationId("background-creation");
  const auto creation = worker.applyDetailed({DecodedMessageKind::ClientRequest, "thread/start", creationId, {}});
  static_cast<void>(worker.completeCreatedThread({DecodedMessageKind::ClientResult,
                                                  "thread/start",
                                                  creationId,
                                                  {{"thread", Value::Object{{"id", "background-created"}}}},
                                                  creation.primary},
                                                 *transition.command,
                                                 "background-created"));
  require(spinUntil(
              [&] {
                return list->currentItem() ==
                           threadItem(list, "navigation-thread") &&
                       threadItem(list, "background-created") == draft &&
                       threadAccessibleText(list, draft,
                                            QAccessible::Description)
                           .contains(QStringLiteral(
                               "Waiting for prompt to enter conversation"));
              },
              3000),
          "canonical creation completion preserves both row identity and "
          "later navigation");
  static_cast<void>(
      worker.completePrompt(localPrompt, true, {}, "background-turn"));
  require(spinUntil(
              [&] {
                return list->currentItem() ==
                           threadItem(list, "navigation-thread") &&
                       threadItem(list, "background-created") == draft &&
                       threadAccessibleText(list, draft,
                                            QAccessible::Description)
                           .contains(QStringLiteral(
                               "Waiting for prompt to enter conversation"));
              },
              3000),
          "prompt acceptance retains background pending feedback without a "
          "selection override");
  require(selectThread(list, "background-created") && approval &&
              approval->currentData() == QStringLiteral("untrusted"),
          "selecting the completed background thread restores its exact "
          "promoted settings draft");
}

void createdThreadSelectionSurvivesRescan(
    Configuration& configuration, bool navigateAway, bool notificationFirst, bool contended, bool queuedBinding = false) {
    std::cerr << "Creation rescan: navigateAway=" << navigateAway << " notificationFirst=" << notificationFirst
              << " contended=" << contended << " queuedBinding=" << queuedBinding << '\n';
    FrontendSession session(configuration);
    ThreadChannels& channels = FrontendSessionTestPeer::channels(session);
    NodeGraph& graph = FrontendSessionTestPeer::graph(session);
    WorkerLogic worker(graph, channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "other-selection", "Deliberate later selection");
    spin(40);
    auto* newThread = shell.findChild<QPushButton*>(QStringLiteral("threadNewButton"));
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    auto* editor = shell.findChild<ExpandingPromptEditor*>(QStringLiteral("upcomingPromptEditor"));
    auto* view = dynamic_cast<middle::ConversationView*>(shell.findChild<QWidget*>(QStringLiteral("conversationScroll")));
    auto* title = shell.findChild<QLabel*>(QStringLiteral("conversationTitle"));
    QTimer::singleShot(0, &shell, [] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            dialog->accept();
        }
    });
    require(newThread && list && editor && view && title, "creation rescan exposes the real shell controls");
    if (newThread && list && editor && view && title) {
        newThread->click();
        spin(30);
        require(submit(editor, QStringLiteral("first prompt survives promotion")), "creation rescan admits the first prompt");
        std::optional<RuntimeAction> create;
        for (auto& message : takeQtMessages(channels)) {
            if (auto* action = std::get_if<RuntimeAction>(&message); action && action->kind == RuntimeActionKind::CreateThread) {
                create = std::move(*action);
            }
        }
        require(create.has_value(), "creation rescan dispatches one typed create action");
        if (create) {
            auto admitted = worker.admitFirstPrompt(std::move(*create));
            require(admitted.command.has_value(), "creation rescan admits one worker creation");
            if (admitted.command) {
                const auto temporaryId = admitted.command->thread->id().canonical;
                require(spinUntil([&] {
                            return view->presentedThreadId() == temporaryId;
                        }),
                        "the worker-local conversation is selected before promotion");
                if (navigateAway) {
                    require(selectThread(list, "other-selection"), "the user deliberately navigates away after local admission");
                }
                const ProtocolRequestId creationId("rescan-creation");
                const auto creation = worker.applyDetailed({DecodedMessageKind::ClientRequest, "thread/start", creationId, {}});
                spin(30);
                Value::Object created{{"id", "rescan-created"}, {"status", Value::Object{{"type", "idle"}}}};
                if (notificationFirst) {
                    static_cast<void>(worker.apply(
                        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt, {{"thread", Value(created)}}}));
                    spin(30);
                }
                if (queuedBinding) {
                    FrontendSessionTestPeer::deliverGraphChanged(session, {graph.publishedRevision(), {}, {}, true});
                }
                while (channels.workerToQtSizeApprox() < ThreadChannels::WorkerToQtCapacity - ThreadChannels::WorkerToQtReservedSlots) {
                    ProtocolDiagnostic filler;
                    static_cast<void>(channels.sendProtocolDiagnostic(filler));
                }
                require(worker.completeCreatedThread(
                            {DecodedMessageKind::ClientResult, "thread/start", creationId, {{"thread", Value(created)}}, creation.primary},
                            *admitted.command,
                            "rescan-created") == ChannelSendStatus::CoalescedRescan,
                        "creation completion uses the real coalesced graph delivery path");
                if (!notificationFirst) {
                    static_cast<void>(worker.apply(
                        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt, {{"thread", Value(created)}}}));
                }
                if (queuedBinding) {
                    std::vector<WorkerToQtMessage> deferred;
                    WorkerToQtMessage message;
                    while (channels.tryReceiveForQt(message)) {
                        deferred.emplace_back(std::move(message));
                    }
                    // The writer has promoted the thread, but Qt's queued rebind
                    // runs before the corresponding worker notification is delivered.
                    spin(20);
                    for (const auto& notification : deferred) {
                        if (const auto* change = std::get_if<GraphChanged>(&notification)) {
                            FrontendSessionTestPeer::deliverGraphChanged(session, *change);
                        }
                    }
                }
                if (contended) {
                    auto write = graph.write();
                    FrontendSessionTestPeer::drainWorkerMessages(session);
                    static_cast<void>(write.finish());
                }
                const std::string expected = navigateAway ? "other-selection" : "rescan-created";
                require(spinUntil([&] {
                            const auto* selected = threadItem(list, expected);
                            return selected && threadItem(list, "rescan-created") && !threadItem(list, temporaryId) &&
                                   list->currentItem() == selected && selected->isSelected() &&
                                   list->selectionModel()->selectedRows().size() == 1 && view->presentedThreadId() == expected &&
                                   title->toolTip() != QStringLiteral("Select a thread");
                        }),
                        navigateAway ? "coalesced creation preserves deliberate later navigation"
                                     : "coalesced creation selects and displays the canonical conversation");
                require(threadItem(list, "rescan-created") && !threadItem(list, temporaryId),
                        "promotion retains one canonical row and retires the temporary identity");
                if (!navigateAway) {
                    require(localPromptCard(shell, "first prompt survives promotion"),
                            "the first prompt remains visible without manual selection");
                }
                std::size_t hydrations = 0;
                for (const auto& message : takeQtMessages(channels)) {
                    if (const auto* action = std::get_if<NodeAction>(&message);
                        action && action->kind == NodeActionKind::Hydrate && action->target == admitted.command->thread) {
                        ++hydrations;
                    }
                }
                require(hydrations == 0, "canonical creation display needs no redundant history hydration");
            }
        }
    }
}

void optimisticCreationIgnoresAnotherCreationCorrelation(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  spin(40);

  auto *newThread =
      shell.findChild<QPushButton *>(QStringLiteral("threadNewButton"));
  QTimer::singleShot(0, &shell, [] {
    if (auto *dialog =
            qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  require(newThread != nullptr,
          "the creation-correlation fixture exposes New thread");
  if (!newThread)
    return;
  newThread->click();
  spin(30);

  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  QTreeWidgetItem *const foregroundDraft = threadItem(list, "draft:new-thread");
  require(foregroundDraft && list->currentItem() == foregroundDraft,
          "the foreground optimistic draft begins selected");
  if (!foregroundDraft)
    return;

  RuntimeAction background;
  background.kind = RuntimeActionKind::CreateThread;
  background.correlation = "different-creation-correlation";
  background.promptText = "background creation prompt";
  background.payload.emplace(
      "threadStart",
      Value(Value::Object{{"cwd", Value("/tmp")},
                          {"name", Value("Different creation")}}));
  background.payload.emplace("turnStart", Value(Value::Object{}));
  PromptTransition transition = worker.admitFirstPrompt(std::move(background));
  require(transition.command.has_value(),
          "the worker admits a distinct correlated background creation");
  if (!transition.command)
    return;

  const std::string backgroundThreadId =
      transition.command->thread->id().canonical;
  require(spinUntil(
              [&] { return threadItem(list, backgroundThreadId) != nullptr; }),
          "the differently correlated worker draft is visible in the list");
  require(list->currentItem() == foregroundDraft &&
              list->currentItem()->data(0, Qt::UserRole).toString() ==
                  QStringLiteral("draft:new-thread") &&
              threadItem(list, backgroundThreadId) != foregroundDraft,
          "a worker SelectThread for another creation correlation cannot "
          "hijack the foreground optimistic selection");
}

void promptDraftsFollowVisibleThreadSelection(Configuration& configuration) {
    FrontendSession session(configuration);
    ThreadChannels& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    applyThread(worker, "draft-a", "Draft A");
    applyThread(worker, "draft-b", "Draft B");
    markThreadReady(session, worker, "draft-a");
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    auto* editor = shell.findChild<codexui::ExpandingPromptEditor*>(QStringLiteral("upcomingPromptEditor"));
    auto* send = shell.findChild<QPushButton*>(QStringLiteral("composerSendButton"));
    const bool ready = list && editor && send && spinUntil([&] {
                           return threadItem(list, "draft-a") && threadItem(list, "draft-b");
                       });
    require(ready, "per-thread prompt fixture exposes the real thread list and composer");
    if (ready) {
        require(selectThread(list, "draft-a"), "the first thread becomes visibly selected");
        const QString first = QStringLiteral("  draft A α\n\nlast line\n");
        editor->insertPlainText(first);
        require(threadAccessibleText(list, threadItem(list, "draft-a"), QAccessible::Description).contains("Unsent draft"),
                "the real shell exposes its active thread's unsent draft accessibly");
        require(selectThread(list, "draft-b") && editor->toPlainText().isEmpty(),
                "selecting a hydrating thread immediately shows its own empty prompt");
        editor->insertPlainText(QStringLiteral("draft B"));
        require(selectThread(list, "draft-a") && editor->toPlainText() == first,
                "returning through the thread list restores exact unsent text");
        require(selectThread(list, "draft-b") && editor->toPlainText() == QStringLiteral("draft B"),
                "the hydrating thread also retains its independent unsent text");
        require(selectThread(list, "draft-a") && spinUntil([&] {
                    return send->isEnabled();
                }),
                "the selected ready thread permits submission of its own draft");
        static_cast<void>(takeQtMessages(channels));
        send->click();
        require(editor->toPlainText().isEmpty(), "admission clears the visibly submitted prompt");
        require(!threadAccessibleText(list, threadItem(list, "draft-a"), QAccessible::Description).contains("Unsent draft") &&
                    threadAccessibleText(list, threadItem(list, "draft-b"), QAccessible::Description).contains("Unsent draft"),
                "admission clears A's ring description while B retains its independent draft");
        const auto messages = takeQtMessages(channels);
        std::size_t submissions = 0;
        for (const auto& message : messages) {
            if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::SubmitPrompt) {
                ++submissions;
                require(action->target && action->target->id().canonical == "draft-a" && action->promptText == first.toStdString(),
                        "the restored prompt is sent to its owning thread exactly");
            }
        }
        require(submissions == 1, "Send admits exactly one prompt");
        require(selectThread(list, "draft-b") && editor->toPlainText() == QStringLiteral("draft B"),
                "sending A preserves B's unsent prompt");
        require(selectThread(list, "draft-a") && editor->toPlainText().isEmpty(), "switching back does not resurrect an admitted prompt");
    }
}

void saturatedShellKeepsTheEditorDraft(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "saturated-shell", "Saturated shell");
  require(spinUntil([&] {
            return threadItem(shell.findChild<QTreeWidget *>(
                                  QStringLiteral("threadList")),
                              "saturated-shell") != nullptr;
          }),
          "saturation fixture renders its shared thread");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(selectThread(list, "saturated-shell"),
          "saturation fixture selects its graph thread");
  static_cast<void>(takeQtMessages(channels));

  std::size_t admissions = 0;
  for (;;) {
    RuntimeAction filler;
    filler.kind = RuntimeActionKind::RefreshCatalogs;
    filler.correlation = "shell-fill-" + std::to_string(admissions);
    const ChannelSendStatus status = session.sendRuntimeAction(filler);
    if (status == ChannelSendStatus::QueueFull)
      break;
    ++admissions;
  }

  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  const QString retained = QStringLiteral("retain after visible rejection");
  require(submit(editor, retained),
          "the enabled composer reaches the saturated typed boundary");
  spin(20);
  require(editor && editor->toPlainText() == retained,
          "a rejected prompt remains editable in the existing composer");

  const std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  const bool hasPrompt = std::ranges::any_of(messages, [](const auto &message) {
    const auto *action = std::get_if<NodeAction>(&message);
    return action && action->kind == NodeActionKind::SubmitPrompt;
  });
  require(
      messages.size() == admissions && !hasPrompt,
      "visible rejection neither admits nor retries the non-idempotent prompt");
}

void saturatedRenameRetainsAuthoredName(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "rename-retention", "Original name");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil(
              [&] { return threadItem(list, "rename-retention") != nullptr; }),
          "rename-retention fixture renders its shared thread");
  static_cast<void>(takeQtMessages(channels));

  std::size_t fillers = 0;
  for (;;) {
    RuntimeAction filler;
    filler.kind = RuntimeActionKind::RefreshCatalogs;
    filler.correlation = "rename-fill-" + std::to_string(fillers);
    const ChannelSendStatus status = session.sendRuntimeAction(filler);
    if (status == ChannelSendStatus::QueueFull)
      break;
    ++fillers;
  }

  const auto openRename = [&]() -> QAction * {
    const QPoint point =
        list->visualItemRect(threadItem(list, "rename-retention")).center();
    QMetaObject::invokeMethod(list, "customContextMenuRequested",
                              Qt::DirectConnection, Q_ARG(QPoint, point));
    auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    if (menu)
      for (QAction *action : menu->actions())
        if (action && action->text() == QStringLiteral("Rename"))
          return action;
    return nullptr;
  };

  const QString exact = QStringLiteral("Exact queued rename");
  QAction *rename = openRename();
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    auto *edit = dialog ? dialog->findChild<QLineEdit *>() : nullptr;
    if (edit) {
      edit->setText(exact);
      dialog->accept();
    }
  });
  if (rename)
    rename->trigger();
  const std::vector<QtToWorkerMessage> rejected = takeQtMessages(channels);
  require(rename && rejected.size() == fillers &&
              std::ranges::none_of(
                  rejected,
                  [](const auto &message) {
                    const auto *action = std::get_if<NodeAction>(&message);
                    return action && action->kind == NodeActionKind::Rename;
                  }),
          "a saturated rename is visibly rejected without being queued");

  bool prefilled = false;
  rename = openRename();
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    auto *edit = dialog ? dialog->findChild<QLineEdit *>() : nullptr;
    prefilled = edit && edit->text() == exact;
    if (dialog)
      dialog->accept();
  });
  if (rename)
    rename->trigger();
  const std::vector<QtToWorkerMessage> admitted = takeQtMessages(channels);
  const auto action = std::ranges::find_if(admitted, [](const auto &message) {
    const auto *candidate = std::get_if<NodeAction>(&message);
    return candidate && candidate->kind == NodeActionKind::Rename;
  });
  bool exactPayload = false;
  if (action != admitted.end()) {
    const auto &renameAction = std::get<NodeAction>(*action);
    const auto name = renameAction.payload.find("name");
    exactPayload = name != renameAction.payload.end() &&
                   name->second.asString() &&
                   *name->second.asString() == exact.toStdString();
  }
  require(rename && prefilled && admitted.size() == 1 && exactPayload,
          "reopening Rename recovers the authored name and deliberately "
          "admits it exactly once");
}

void modalThreadActionCannotOutliveItsExactTarget(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "modal-lifetime", "Modal lifetime");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] { return threadItem(list, "modal-lifetime"); }),
          "the modal-lifetime fixture renders its exact thread");
  if (!threadItem(list, "modal-lifetime"))
    return;
  const QPoint point =
      list->visualItemRect(threadItem(list, "modal-lifetime")).center();
  QMetaObject::invokeMethod(list, "customContextMenuRequested",
                            Qt::DirectConnection, Q_ARG(QPoint, point));
  auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
  QAction *rename = nullptr;
  if (menu)
    for (QAction *action : menu->actions())
      if (action && action->text() == QStringLiteral("Rename")) {
        rename = action;
        break;
      }
  static_cast<void>(takeQtMessages(channels));
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    auto *edit = dialog ? dialog->findChild<QLineEdit *>() : nullptr;
    if (edit)
      edit->setText(QStringLiteral("Must not reach replacement"));
    static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                    "thread/deleted",
                                    std::nullopt,
                                    {{"threadId", Value("modal-lifetime")}}}));
    if (dialog)
      dialog->accept();
  });
  if (rename)
    rename->trigger();
  spin(30);
  const std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  require(rename &&
              std::ranges::none_of(
                  messages,
                  [](const QtToWorkerMessage &message) {
                    const auto *action = std::get_if<NodeAction>(&message);
                    return action && action->kind == NodeActionKind::Rename;
                  }),
          "closing a thread inside Rename prevents the modal result from "
          "submitting or retaining an action for the retired target");
}

void saturatedWorkerEffectsKeepNewestUiState(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "effect-first", "First selection");
  applyThread(worker, "effect-second", "Newest selection");
  require(spinUntil([&] {
            auto *list =
                shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
            return threadItem(list, "effect-first") &&
                   threadItem(list, "effect-second") &&
                   channels.workerToQtSizeApprox() == 0;
          }),
          "effect-saturation fixture renders both shared threads");

  NodeRef first;
  NodeRef second;
  {
    auto read = graph.tryRead();
    first = read->find({NodeKind::Thread, "effect-first"});
    second = read->find({NodeKind::Thread, "effect-second"});
  }
  std::size_t oldNotices = 0;
  while (channels.workerToQtSizeApprox() <
         ThreadChannels::WorkerToQtCapacity -
             ThreadChannels::WorkerToQtReservedSlots) {
    require(worker.showNotice("old notice " + std::to_string(oldNotices)) ==
                ChannelSendStatus::Accepted,
            "ordinary sequenced notice fills only ordinary queue capacity");
    ++oldNotices;
  }
  require(worker.showNotice("newest visible notice") ==
                  ChannelSendStatus::CoalescedRescan &&
              worker.selectThread(first) ==
                  ChannelSendStatus::CoalescedRescan &&
              worker.selectThread(second) == ChannelSendStatus::CoalescedRescan,
          "saturated graph updates retain one reconstructable fallback");

  for (int pass = 0;
       pass < 1024 &&
       (channels.workerToQtSizeApprox() != 0 || channels.rescanPending());
       ++pass)
    FrontendSessionTestPeer::drainWorkerMessages(session);

  require(
      spinUntil(
          [&] {
            auto *list =
                shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
            auto *bar = shell.findChild<QFrame *>(
                QStringLiteral("conversationNoticeBar"));
            const auto labels =
                bar ? bar->findChildren<QLabel *>() : QList<QLabel *>{};
            return channels.workerToQtSizeApprox() == 0 &&
                   !channels.rescanPending() && list &&
                   list->currentItem() == threadItem(list, "effect-second") &&
                   !labels.empty() &&
                   labels.front()->text() ==
                       QStringLiteral("newest visible notice");
          },
          3000),
      "Qt ignores older queued effects after reconstructing the newest "
      "sequenced graph fallback");
}

void saturatedInteractionRetainsAuthoredInput(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "retained-input", "Retained input");
  static_cast<void>(worker.applyDetailed(
      {DecodedMessageKind::ServerRequest,
       "item/tool/requestUserInput",
       ProtocolRequestId("retained-question"),
       {{"threadId", Value("retained-input")},
        {"turnId", Value("retained-turn")},
        {"itemId", Value("retained-item")},
        {"isBlocking", Value(true)},
        {"questions", Value(Value::Array{Value(Value::Object{
                          {"id", Value("answer")},
                          {"question", Value("What should be retained?")},
                          {"options", Value(Value::Array{})}})})}}}));

  auto *review = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestReviewButton"));
  require(spinUntil([&] {
            return review && review->isVisible() && review->isEnabled();
          }),
          "user-input request exposes the existing Review action");
  if (!review)
    return;
  static_cast<void>(takeQtMessages(channels));

  std::size_t fillers = 0;
  for (;;) {
    RuntimeAction filler;
    filler.kind = RuntimeActionKind::RefreshCatalogs;
    filler.correlation = "input-fill-" + std::to_string(fillers);
    const ChannelSendStatus status = session.sendRuntimeAction(filler);
    if (status == ChannelSendStatus::QueueFull)
      break;
    ++fillers;
  }

  const QString exact = QStringLiteral("exact answer retained at saturation");
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    const auto edits = dialog->findChildren<QPlainTextEdit *>();
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    if (edits.size() == 1 && buttons) {
      edits.front()->setPlainText(exact);
      buttons->button(QDialogButtonBox::Ok)->click();
    } else {
      require(false, "the saturated request opens its multiline answer editor");
      dialog->reject();
    }
  });
  review->click();
  spin();
  const std::vector<QtToWorkerMessage> rejected = takeQtMessages(channels);
  require(rejected.size() == fillers &&
              std::ranges::none_of(
                  rejected,
                  [](const auto &message) {
                    const auto *action = std::get_if<NodeAction>(&message);
                    return action &&
                           action->kind == NodeActionKind::ResolveInteraction;
                  }),
          "a saturated response is not queued or retried automatically");

  bool prefilled = false;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    const auto edits = dialog->findChildren<QPlainTextEdit *>();
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    prefilled = edits.size() == 1 && edits.front()->toPlainText() == exact;
    if (prefilled && buttons) {
      buttons->button(QDialogButtonBox::Ok)->click();
    } else {
      dialog->reject();
    }
  });
  review->click();
  const std::vector<QtToWorkerMessage> admitted = takeQtMessages(channels);
  const auto response = std::ranges::find_if(admitted, [](const auto &message) {
    const auto *action = std::get_if<NodeAction>(&message);
    return action && action->kind == NodeActionKind::ResolveInteraction;
  });
  bool exactPayload = false;
  if (response != admitted.end()) {
    const auto &action = std::get<NodeAction>(*response);
    const auto choice = action.payload.find("choice");
    const auto input = action.payload.find("input");
    if (choice != action.payload.end() && choice->second.asString() &&
        *choice->second.asString() == "submit" &&
        input != action.payload.end() && input->second.asObject()) {
      const auto answer = input->second.asObject()->find("answer");
      if (answer != input->second.asObject()->end() &&
          answer->second.asObject()) {
        const auto values = answer->second.asObject()->find("answers");
        exactPayload = values != answer->second.asObject()->end() &&
                       values->second.asArray() &&
                       values->second.asArray()->size() == 1 &&
                       values->second.asArray()->front().asString() &&
                       *values->second.asArray()->front().asString() ==
                           exact.toStdString();
      }
    }
  }
  require(prefilled && admitted.size() == 1 && exactPayload &&
              std::get<NodeAction>(*response).payload.size() == 2,
          "reopening Review recovers the exact authored input and a deliberate "
          "submit admits it once");
}

void recoveryOnlyPromptRestoresToComposer(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "recovery-source", "Recovery source");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil(
              [&] { return threadItem(list, "recovery-source") != nullptr; }) &&
              selectThread(list, "recovery-source"),
          "recovery fixture selects its original provider thread");
  static_cast<void>(takeQtMessages(channels));

  const QString exact = QStringLiteral("preserve this exact unsent prompt");
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  require(submit(editor, exact),
          "recovery fixture admits the prompt into the typed mailbox");
  std::vector<QtToWorkerMessage> authored = takeQtMessages(channels);
  auto promptAction = std::ranges::find_if(authored, [](const auto &message) {
    const auto *action = std::get_if<NodeAction>(&message);
    return action && action->kind == NodeActionKind::SubmitPrompt;
  });
  if (promptAction == authored.end()) {
    require(false, "recovery fixture receives the admitted prompt action");
    return;
  }
  PromptTransition transition =
      worker.admitPrompt(std::move(std::get<NodeAction>(*promptAction)));
  require(transition.command.has_value(),
          "worker starts one provider-bound prompt command");

  static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification,
                                  "thread/deleted",
                                  std::nullopt,
                                  {{"threadId", Value("recovery-source")}}}));
  std::string recoveryId;
  require(spinUntil([&] {
            if (!list)
              return false;
            for (QTreeWidgetItemIterator current(list); *current; ++current) {
              const std::string id =
                  (*current)->data(0, Qt::UserRole).toString().toStdString();
              if (id.starts_with("local-recovery-thread:")) {
                recoveryId = id;
                return true;
              }
            }
            return false;
          }),
          "thread deletion exposes a recovery-only local thread");
  static_cast<void>(takeQtMessages(channels));
  require(!recoveryId.empty() && selectThread(list, recoveryId),
          "the recovery-only thread can be inspected without hydration");
  const std::vector<QtToWorkerMessage> inspectionActions =
      takeQtMessages(channels);
  const bool hydratedRecovery =
      std::ranges::any_of(inspectionActions, [](const auto &message) {
        const auto *action = std::get_if<NodeAction>(&message);
        return action && action->kind == NodeActionKind::Hydrate;
      });
  auto *send =
      shell.findChild<QPushButton *>(QStringLiteral("composerSendButton"));
  QPushButton *restore = nullptr;
  require(spinUntil([&] {
            restore = shell.findChild<QPushButton *>(
                QStringLiteral("promptRecoveryButton"));
            return restore && restore->isVisible();
          }) &&
              send && !send->isEnabled() && !hydratedRecovery,
          "recovery-only selection disables normal send and shows one explicit "
          "restore action");
  if (!restore)
    return;

  middle::ComposerPane *composer = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>()) {
    composer = dynamic_cast<middle::ComposerPane *>(widget);
    if (composer)
      break;
  }
  const QString existingDraft =
      QStringLiteral("keep this newer composer draft unchanged");
  const std::vector<AttachmentDraft> existingAttachments{
      {"/tmp/newer-draft.txt", "newer-draft.txt", "text/plain", 23}};
  if (editor)
    editor->setPlainText(existingDraft);
  if (composer)
    composer->setAttachments(existingAttachments);
  restore->click();
  spin(40);
  const std::vector<QtToWorkerMessage> guardedRestore =
      takeQtMessages(channels);
  require(composer && editor && editor->toPlainText() == existingDraft &&
              composer->attachments() == existingAttachments &&
              list->currentItem() == threadItem(list, recoveryId) &&
              restore->isVisible() && guardedRestore.empty(),
          "Restore leaves a newer composer draft and its attachments intact");
  if (!composer || !editor)
    return;
  editor->clear();
  composer->setAttachments({});

  restore->click();
  spin(40);
  const std::vector<QtToWorkerMessage> afterRestore = takeQtMessages(channels);
  const bool sentAutomatically =
      std::ranges::any_of(afterRestore, [](const auto &message) {
        if (const auto *action = std::get_if<NodeAction>(&message))
          return action->kind == NodeActionKind::SubmitPrompt;
        if (const auto *action = std::get_if<RuntimeAction>(&message))
          return action->kind == RuntimeActionKind::CreateThread;
        return false;
      });
  require(editor && editor->toPlainText() == exact &&
              threadItem(list, "draft:new-thread") == list->currentItem() &&
              send && send->isEnabled() && !sentAutomatically,
          "Restore moves the exact text into a new-thread composer draft "
          "without sending it");
}

void providerNoticesReachTheTransientSurface(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "notice-thread", "Notice thread");
  spin(40);

  auto *bar =
      shell.findChild<QFrame *>(QStringLiteral("conversationNoticeBar"));
  auto noticeText = [bar] {
    const auto labels = bar ? bar->findChildren<QLabel *>() : QList<QLabel *>{};
    return labels.empty() ? QString{} : labels.front()->text();
  };

  static_cast<void>(
      worker.apply({DecodedMessageKind::ServerNotification,
                    "warning",
                    std::nullopt,
                    {{"message", Value("Provider warning is visible")}}}));
  require(spinUntil([&] {
            return bar && bar->isVisible() &&
                   noticeText() ==
                       QStringLiteral("Provider warning is visible");
          }) &&
              bar->property("tone").toString() == QStringLiteral("warning"),
          "provider warnings use the canonical non-error notice surface");

  static_cast<void>(
      worker.apply({DecodedMessageKind::ServerNotification,
                    "error",
                    std::nullopt,
                    {{"threadId", Value("notice-thread")},
                     {"message", Value("Provider error is visible")}}}));
  require(spinUntil([&] {
            return noticeText() == QStringLiteral("Provider error is visible");
          }) &&
              bar->property("tone").toString() == QStringLiteral("danger"),
          "provider errors use the canonical error notice surface");

  auto read = graph.tryRead();
  const NodeRef notice =
      read ? read->find({NodeKind::Notice, "provider-notice"}) : NodeRef{};
  const NodeRef thread =
      read ? read->find({NodeKind::Thread, "notice-thread"}) : NodeRef{};
  require(notice && thread &&
              stringFieldEquals(read->state(notice), "method", "error") &&
              !field(read->state(thread), "message"),
          "provider notice state stays isolated from addressed thread facts");
}

void failedHydrationKeepsTheEditorDraft(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "failed-hydration", "Needs reload");
  require(spinUntil([&] {
            return threadItem(shell.findChild<QTreeWidget *>(
                                  QStringLiteral("threadList")),
                              "failed-hydration") != nullptr;
          }),
          "failed hydration fixture renders its graph thread");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(selectThread(list, "failed-hydration"),
          "failed hydration fixture selects its destination");
  static_cast<void>(takeQtMessages(channels));
  NodeRef thread;
  {
    auto read = graph.tryRead();
    thread = read->find({NodeKind::Thread, "failed-hydration"});
  }
  static_cast<void>(
      worker.threadHydration(thread, "failed", "Hydration failed"));
  spin(40);

  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  auto *send =
      shell.findChild<QPushButton *>(QStringLiteral("composerSendButton"));
  const QString retained = QStringLiteral("retain until Reload succeeds");
  editor->setPlainText(retained);
  spin();
  const bool invoked = QMetaObject::invokeMethod(editor, "submitRequested",
                                                 Qt::DirectConnection);
  const std::vector<QtToWorkerMessage> messages = takeQtMessages(channels);
  require(invoked && send && !send->isEnabled() &&
              editor->toPlainText() == retained && messages.empty(),
          "failed hydration disables admission without clearing or queueing "
          "the user-owned draft");
}

void hiddenInspectorRequestsRetireWithTheirExactInteraction(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "hidden-request-thread", "Hidden request thread");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(
      spinUntil([&] { return threadItem(list, "hidden-request-thread"); }) &&
          selectThread(list, "hidden-request-thread"),
      "the hidden-Request fixture binds its exact thread");

  const WorkerApplyResult request =
      worker.applyDetailed({DecodedMessageKind::ServerRequest,
                            "item/commandExecution/requestApproval",
                            ProtocolRequestId("hidden-request"),
                            {{"threadId", Value("hidden-request-thread")},
                             {"turnId", Value("hidden-request-turn")},
                             {"itemId", Value("hidden-request-item")},
                             {"command", Value("make hidden-request")}}});
  middle::InspectorPane *inspector = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>()) {
    inspector = dynamic_cast<middle::InspectorPane *>(widget);
    if (inspector)
      break;
  }
  require(request.primary && inspector,
          "the hidden-Request fixture creates one exact Interaction");
  if (!request.primary || !inspector)
    return;
  inspector->tabs()->setCurrentIndex(3);
  QPointer<QFrame> requestFrame;
  require(spinUntil([&] {
            const auto frames = inspector->findChildren<QFrame *>(
                QStringLiteral("inspectorRequestFrame"));
            if (frames.size() != 1)
              return false;
            requestFrame = frames.front();
            return true;
          }),
          "the exact Interaction materializes one Inspector Request row");
  inspector->tabs()->setCurrentIndex(0);
  spin(20);
  static_cast<void>(worker.resolveInteraction(request.primary));
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  require(spinUntil([&] { return requestFrame.isNull(); }),
          "removing an Interaction retires its Request widget while that tab "
          "is hidden");
  inspector->tabs()->setCurrentIndex(3);
  require(
      inspector->findChildren<QFrame *>(QStringLiteral("inspectorRequestFrame"))
          .isEmpty(),
      "activating Requests does not materialize its retained stale page");
  spin(20);
  require(
      inspector->findChildren<QFrame *>(QStringLiteral("inspectorRequestFrame"))
          .isEmpty(),
      "returning to Requests cannot flash the retired exact action");
}

void requestAncestorMoveRetainsVisibleInteractionIdentity(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  NodeGraph &graph = FrontendSessionTestPeer::graph(session);
  WorkerLogic worker(graph, channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "request-owner-a", "Request owner A");
  applyThread(worker, "request-owner-b", "Request owner B");
  applyThread(worker, "request-selected-c", "Unrelated selected C");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(list, "request-owner-a") &&
                   threadItem(list, "request-owner-b") &&
                   threadItem(list, "request-selected-c");
          }) &&
              selectThread(list, "request-selected-c"),
          "the Request-ancestry fixture selects an unrelated exact Thread");
  QTreeWidgetItem *selectedItem = list ? list->currentItem() : nullptr;
  static_cast<void>(takeQtMessages(channels));

  const WorkerApplyResult request =
      worker.applyDetailed({DecodedMessageKind::ServerRequest,
                            "item/commandExecution/requestApproval",
                            ProtocolRequestId("moving-request"),
                            {{"threadId", Value("request-owner-a")},
                             {"turnId", Value("moving-request-turn")},
                             {"itemId", Value("moving-request-item")},
                             {"command", Value("make moving-request")}}});
  middle::InspectorPane *inspector = nullptr;
  for (QWidget *widget : shell.findChildren<QWidget *>()) {
    inspector = dynamic_cast<middle::InspectorPane *>(widget);
    if (inspector)
      break;
  }
  require(request.primary && inspector,
          "the Request-ancestry fixture creates one exact Interaction");
  if (!request.primary || !inspector || !list || !selectedItem)
    return;
  inspector->tabs()->setCurrentIndex(3);

  QPointer<QFrame> requestFrame;
  QPointer<QPushButton> accept;
  QPointer<QLabel> detail;
  QPointer<QFrame> compactAttention;
  const auto titleHasAttention = [&](std::string_view id) {
    QTreeWidgetItem *item = threadItem(list, id);
    return threadAccessibleText(list, item, QAccessible::Name)
        .startsWith(QStringLiteral("! "));
  };
  require(spinUntil([&] {
            const auto frames = inspector->findChildren<QFrame *>(
                QStringLiteral("inspectorRequestFrame"));
            if (frames.size() != 1)
              return false;
            requestFrame = frames.front();
            accept = requestFrame->findChild<QPushButton *>(
                QStringLiteral("pendingRequestAccept"));
            detail = requestFrame->findChild<QLabel *>(
                QStringLiteral("pendingRequestDetail"));
            auto *compactAccept = shell.findChild<QPushButton *>(
                QStringLiteral("pendingRequestAcceptButton"));
            compactAttention =
                compactAccept
                    ? qobject_cast<QFrame *>(compactAccept->parentWidget())
                    : nullptr;
            return accept && detail && compactAttention &&
                   detail->text().contains(
                       QStringLiteral("Thread: request-owner-a")) &&
                   detail->text().contains(
                       QStringLiteral("Title: Request owner A")) &&
                   compactAttention->accessibleDescription().contains(
                       QStringLiteral("request-owner-a")) &&
                   titleHasAttention("request-owner-a") &&
                   !titleHasAttention("request-owner-b");
          }),
          "exact ancestry supplies the initial Request context and Thread "
          "badge");
  if (!requestFrame || !accept || !detail)
    return;
  shell.activateWindow();
  accept->setFocus(Qt::TabFocusReason);
  require(spinUntil([&] { return accept && accept->hasFocus(); }),
          "the exact visible Request action accepts keyboard focus");

  NodeRef target;
  NodeRef turn;
  NodeRef ownerA;
  NodeRef ownerB;
  {
    auto read = graph.tryRead();
    target = read ? read->relatedAt(request.primary,
                                    RelationKind::InteractionTarget, 0)
                  : NodeRef{};
    turn = read ? read->parent(target) : NodeRef{};
    ownerA = read ? read->parent(turn) : NodeRef{};
    ownerB =
        read ? read->find({NodeKind::Thread, "request-owner-b"}) : NodeRef{};
  }
  require(target && target->id().kind == NodeKind::Item && turn &&
              turn->id().kind == NodeKind::Turn && ownerA && ownerB &&
              ownerA->id().canonical == "request-owner-a",
          "the Request exposes its exact Item, Turn, and Thread ancestry");
  if (!target || !turn || !ownerA || !ownerB)
    return;

#if QT_CONFIG(accessibility)
  QAccessibleInterface *frameInterface =
      QAccessible::queryAccessibleInterface(requestFrame);
  QAccessibleInterface *buttonInterface =
      QAccessible::queryAccessibleInterface(accept);
  const QAccessible::Id frameAccessibleId =
      frameInterface ? QAccessible::uniqueId(frameInterface) : 0;
  const QAccessible::Id buttonAccessibleId =
      buttonInterface ? QAccessible::uniqueId(buttonInterface) : 0;
#endif
  spin(80);
  const qulonglong paneCommitsBefore =
      shell.property("paneCommitInvocations").toULongLong();
  const qulonglong threadRoutesBefore =
      shell.property("threadPaneRoutes").toULongLong();
  const qulonglong targetedThreadRoutesBefore =
      shell.property("targetedThreadPaneRoutes").toULongLong();
  const qulonglong inspectorRoutesBefore =
      shell.property("inspectorRoutes").toULongLong();
  const qulonglong conversationRoutesBefore =
      shell.property("conversationRoutes").toULongLong();
  const qulonglong shellCommitsBefore =
      shell.property("shellRenderCommits").toULongLong();

  GraphChange moved;
  {
    auto write = graph.write();
    write.setParent(ownerB, turn);
    moved = write.finish();
  }
  require(messageAdmitted(channels.sendGraphChanged(std::move(moved))),
          "the exact Request ancestor move reaches the shell");
  require(spinUntil([&] {
              return requestFrame && accept && detail && detail->text().contains(QStringLiteral("Thread: request-owner-b")) &&
                     detail->text().contains(QStringLiteral("Title: Request owner B")) &&
                     !detail->text().contains(QStringLiteral("Thread: request-owner-a")) && compactAttention &&
                     compactAttention->accessibleDescription().contains(QStringLiteral("request-owner-b")) &&
                     !compactAttention->accessibleDescription().contains(QStringLiteral("request-owner-a")) &&
                     !titleHasAttention("request-owner-a") && titleHasAttention("request-owner-b");
          }),
          "moving the exact ancestor transfers Request context and badge");

  const auto frames = inspector->findChildren<QFrame *>(
      QStringLiteral("inspectorRequestFrame"));
  QPushButton *compactAcceptAfter = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestAcceptButton"));
  std::cout << "ancestor state same_frame=" << (frames.size() == 1 && frames.front() == requestFrame)
            << " same_compact=" << (compactAcceptAfter && compactAcceptAfter->parentWidget() == compactAttention)
            << " focus=" << (accept && accept->hasFocus()) << " same_selection=" << (list->currentItem() == selectedItem)
            << " compact_context=" << (compactAttention ? compactAttention->accessibleDescription().toStdString() : "<deleted>")
            << " commits=" << paneCommitsBefore << ':' << shell.property("paneCommitInvocations").toULongLong()
            << " threads=" << threadRoutesBefore << ':' << shell.property("threadPaneRoutes").toULongLong()
            << " targeted_threads=" << targetedThreadRoutesBefore << ':' << shell.property("targetedThreadPaneRoutes").toULongLong()
            << " inspector=" << inspectorRoutesBefore << ':' << shell.property("inspectorRoutes").toULongLong()
            << " conversation=" << conversationRoutesBefore << ':' << shell.property("conversationRoutes").toULongLong()
            << " chrome=" << shellCommitsBefore << ':' << shell.property("shellRenderCommits").toULongLong() << '\n';
  require(frames.size() == 1 && frames.front() == requestFrame &&
              requestFrame->findChild<QPushButton *>(
                  QStringLiteral("pendingRequestAccept")) == accept &&
              compactAcceptAfter &&
              compactAcceptAfter->parentWidget() == compactAttention &&
              compactAttention->accessibleDescription().contains(
                  QStringLiteral("request-owner-b")) &&
              !compactAttention->accessibleDescription().contains(
                  QStringLiteral("request-owner-a")) &&
              accept->hasFocus() && list->currentItem() == selectedItem &&
              selectedItem->isSelected(),
          "ancestry movement preserves both Request surfaces, action focus, "
          "and unrelated Thread selection");
#if QT_CONFIG(accessibility)
  frameInterface = QAccessible::accessibleInterface(frameAccessibleId);
  buttonInterface = QAccessible::accessibleInterface(buttonAccessibleId);
  require(frameAccessibleId != 0 && buttonAccessibleId != 0 && frameInterface &&
              frameInterface->object() == requestFrame &&
              frameInterface->text(QAccessible::Description)
                  .contains(QStringLiteral("request-owner-b")) &&
              !frameInterface->text(QAccessible::Description)
                   .contains(QStringLiteral("request-owner-a")) &&
              buttonInterface && buttonInterface->object() == accept &&
              buttonInterface->role() == QAccessible::Button &&
              buttonInterface->text(QAccessible::Name) ==
                  QStringLiteral("Accept") &&
              buttonInterface->state().focused,
          "ancestry movement preserves accessible object identity and "
          "updates only its authoritative context");
#endif
  // A frame budget may split these three regions; each must still route once.
  const qulonglong completedPasses = shell.property("paneCommitInvocations").toULongLong();
  require(completedPasses >= paneCommitsBefore + 1 && completedPasses <= paneCommitsBefore + 3 &&
              shell.property("threadPaneRoutes").toULongLong() == threadRoutesBefore + 1 &&
              shell.property("targetedThreadPaneRoutes").toULongLong() == targetedThreadRoutesBefore &&
              shell.property("inspectorRoutes").toULongLong() == inspectorRoutesBefore + 1 &&
              shell.property("conversationRoutes").toULongLong() == conversationRoutesBefore &&
              shell.property("shellRenderCommits").toULongLong() == shellCommitsBefore + 1,
          "one Request ancestry change takes one coalesced full Thread route, "
          "one Inspector route, and one chrome commit only");
  spin(80);
  require(shell.property("paneCommitInvocations").toULongLong() == completedPasses,
          "completed Request ancestry routing schedules no idle pane commits");
}

void reverseInteractionCarriesOnlyAuthoredResponse(
    Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "approval-thread", "Approval thread");
  require(spinUntil([&] {
            return threadItem(shell.findChild<QTreeWidget *>(
                                  QStringLiteral("threadList")),
                              "approval-thread") != nullptr;
          }),
          "reverse-interaction fixture renders its target thread");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(selectThread(list, "approval-thread"),
          "pending interaction is scoped to the selected graph thread");
  static_cast<void>(takeQtMessages(channels));

  const WorkerApplyResult request =
      worker.applyDetailed({DecodedMessageKind::ServerRequest,
                            "item/commandExecution/requestApproval",
                            ProtocolRequestId("approval-typed"),
                            {{"threadId", Value("approval-thread")},
                             {"turnId", Value("approval-turn")},
                             {"itemId", Value("approval-item")},
                             {"command", Value("echo secret protocol fact")},
                             {"cwd", Value("/provider/cwd")}}});
  require(request.primary != nullptr,
          "decoded server request creates one pending interaction node");
  auto *accept = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestAcceptButton"));
  require(spinUntil([&] {
            return accept && accept->isVisible() && accept->isEnabled();
          }),
          "controller sees the existing actionable approval UI");
  if (!accept)
    return;
  accept->click();

  const std::vector<QtToWorkerMessage> responses = takeQtMessages(channels);
  const NodeAction *response = nullptr;
  std::size_t responseCount = 0;
  for (const QtToWorkerMessage &message : responses) {
    const auto *candidate = std::get_if<NodeAction>(&message);
    if (candidate && candidate->kind == NodeActionKind::ResolveInteraction) {
      response = candidate;
      ++responseCount;
    }
  }
  const auto choice = response ? response->payload.find("choice")
                               : Value::Object::const_iterator{};
  require(
      responseCount == 1 && response && response->target == request.primary &&
          response->payload.size() == 1 && choice != response->payload.end() &&
          choice->second.asString() && *choice->second.asString() == "accept" &&
          !response->payload.contains("command") &&
          !response->payload.contains("cwd") && response->promptText.empty() &&
          response->attachments.empty(),
      "approval sends one typed action containing only authored decision data");

  if (response) {
      static_cast<void>(worker.failInteractionResponse(request.primary, "CodexBridge rejected the response", response->payload));
  }
  auto *review = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestReviewButton"));
  const bool recoveryPresented = spinUntil([&] {
      return review && review->isVisible() && review->isEnabled() && !accept->isVisible();
  });
  spin(40);
  const std::vector<QtToWorkerMessage> automaticRetry = takeQtMessages(channels);
  require(recoveryPresented && automaticRetry.empty() && review && review->isVisible() && review->isEnabled() && !accept->isVisible(),
          "a rejected bridge response preserves Review without an automatic "
          "retry or a misleading direct action");
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    auto *buttons = dialog ? dialog->findChild<QDialogButtonBox *>() : nullptr;
    if (buttons)
      buttons->button(QDialogButtonBox::Ok)->click();
  });
  if (review)
    review->click();
  const std::vector<QtToWorkerMessage> deliberateRetry =
      takeQtMessages(channels);
  std::optional<NodeAction> retry;
  const std::size_t deliberateCount =
      std::ranges::count_if(deliberateRetry, [&](const auto &message) {
        const auto *candidate = std::get_if<NodeAction>(&message);
        const bool matches =
            candidate &&
            candidate->kind == NodeActionKind::ResolveInteraction &&
            candidate->target == request.primary;
        if (matches)
          retry = *candidate;
        return matches;
      });
  require(deliberateCount == 1 && retry && response &&
              retry->payload == response->payload,
          "Review deliberately resubmits the exact retained response once "
          "after bridge rejection");
  require(spinUntil([&] { return review && !review->isEnabled(); }),
          "a retained retry stays single-flight until the worker acknowledges "
          "its outcome");
  if (review)
    review->click();
  spin(20);
  require(takeQtMessages(channels).empty(),
          "a retained retry cannot be admitted twice before authoritative "
          "acknowledgement");
  if (retry)
    static_cast<void>(worker.failInteractionResponse(
        request.primary, "CodexBridge rejected the retried response",
        retry->payload));
  require(spinUntil([&] { return review && review->isEnabled(); }),
          "the authoritative retry failure restores the retained response for "
          "deliberate recovery");
}

void openRequestTracksAuthorityAndRetirement(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  Value::Object question{{"id", Value("answer")},
                         {"header", Value("Question")},
                         {"question", Value("Keep this answer")},
                         {"isOther", Value(true)},
                         {"options", Value(Value::Array{})}};
  const auto request = worker.applyDetailed(
      {DecodedMessageKind::ServerRequest, "item/tool/requestUserInput",
       ProtocolRequestId("review-lifetime"),
       {{"questions", Value(Value::Array{Value(std::move(question))})}}});
  auto *review = shell.findChild<QPushButton *>("pendingRequestReviewButton");
  require(spinUntil([&] { return review && review->isVisible() && review->isEnabled(); }),
          "request is available for review");
  if (!review || !request.primary)
    return;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    auto *buttons = dialog ? dialog->findChild<QDialogButtonBox *>() : nullptr;
    auto* answer = dialog ? dialog->findChild<QPlainTextEdit*>() : nullptr;
    require(buttons && answer, "review exposes native submission and answer controls");
    if (!buttons || !answer) {
      if (dialog) dialog->reject();
      return;
    }
    answer->setPlainText(QStringLiteral("Preserve α🙂\n\nSecond paragraph"));
    auto *submit = buttons->button(QDialogButtonBox::Ok);
    static_cast<void>(worker.bridgeState("test-controller", "observer", "other", 1, "ready"));
    require(spinUntil([&] { return !submit->isEnabled(); }),
            "open review disables submission when control is lost");
    static_cast<void>(worker.bridgeState("test-controller", "controller", "test-controller", 1, "ready"));
    require(spinUntil([&] {
                return submit->isEnabled();
            }) &&
                answer->toPlainText() == QStringLiteral("Preserve α🙂\n\nSecond paragraph"),
            "restored authority preserves the exact editor and authored answer");
    static_cast<void>(worker.resolveInteraction(request.primary));
    require(spinUntil([&] { return !dialog->isVisible() && !submit->isEnabled(); }),
            "retired request closes its review without a click");
    submit->click();
    const auto actions = takeQtMessages(channels);
    require(std::ranges::none_of(actions, [](const auto &message) {
              const auto *action = std::get_if<NodeAction>(&message);
              return action && action->kind == NodeActionKind::ResolveInteraction;
            }), "disabled review sends no response for the retired request");
    dialog->reject();
  });
  review->click();
}

void compactAttentionKeepsExactVisibleTarget(Configuration &configuration) {
  FrontendSession session(configuration);
  ThreadChannels &channels = FrontendSessionTestPeer::channels(session);
  WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
  ShellWidget shell(session);
  shell.resize(1500, 850);
  shell.show();
  makeReady(worker);
  applyThread(worker, "attention-identity", "Attention identity");
  auto *list = shell.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  require(spinUntil([&] {
            return threadItem(list, "attention-identity") != nullptr;
          }) &&
              selectThread(list, "attention-identity"),
          "attention identity fixture selects its target thread");
  static_cast<void>(takeQtMessages(channels));

  const WorkerApplyResult first =
      worker.applyDetailed({DecodedMessageKind::ServerRequest,
                            "item/commandExecution/requestApproval",
                            ProtocolRequestId("attention-first"),
                            {{"threadId", Value("attention-identity")},
                             {"command", Value("first visible command")}}});
  const WorkerApplyResult second =
      worker.applyDetailed({DecodedMessageKind::ServerRequest,
                            "item/commandExecution/requestApproval",
                            ProtocolRequestId("attention-second"),
                            {{"threadId", Value("attention-identity")},
                             {"command", Value("second visible command")}}});
  auto *accept = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestAcceptButton"));
  QWidget *attention = accept ? accept->parentWidget() : nullptr;
  require(first.primary && second.primary && spinUntil([&] {
            return accept && accept->isVisible() && accept->isEnabled() &&
                   attention &&
                   attention->accessibleDescription().contains(
                       QStringLiteral("first visible command"));
          }),
          "compact attention initially presents the first exact request");
  if (!first.primary || !second.primary || !accept || !attention)
    return;

  shell.activateWindow();
  accept->setFocus(Qt::TabFocusReason);
  require(
      spinUntil([&] { return shell.isActiveWindow() && accept->hasFocus(); }),
      "the visible request action accepts keyboard focus");
  static_cast<void>(takeQtMessages(channels));
  static_cast<void>(worker.resolveInteraction(first.primary));

  // Until the queued graph change is rendered, the pixels still describe the
  // first request. Its exact NodeRef has ended, so activation must be a no-op;
  // it must never fall through to the newly ranked second request.
  accept->click();
  const std::vector<QtToWorkerMessage> raced = takeQtMessages(channels);
  require(std::ranges::none_of(raced,
                               [](const auto &message) {
                                 const auto *action =
                                     std::get_if<NodeAction>(&message);
                                 return action &&
                                        action->kind ==
                                            NodeActionKind::ResolveInteraction;
                               }),
          "activation during an attention change never targets a request the "
          "user has not seen");

  auto *review = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestReviewButton"));
  auto *reject = shell.findChild<QPushButton *>(
      QStringLiteral("pendingRequestRejectButton"));
  auto *editor = shell.findChild<codexui::ExpandingPromptEditor *>(
      QStringLiteral("upcomingPromptEditor"));
  require(spinUntil([&] {
            return attention->accessibleDescription().contains(
                       QStringLiteral("second visible command")) &&
                   editor && editor->hasFocus();
          }) &&
              !accept->hasFocus() && (!review || !review->hasFocus()) &&
              (!reject || !reject->hasFocus()),
          "semantic request replacement transfers focus before controls "
          "retarget");

  accept->click();
  const std::vector<QtToWorkerMessage> visibleResponse =
      takeQtMessages(channels);
  require(std::ranges::count_if(
              visibleResponse,
              [&](const auto &message) {
                const auto *action = std::get_if<NodeAction>(&message);
                return action &&
                       action->kind == NodeActionKind::ResolveInteraction &&
                       action->target == second.primary;
              }) == 1,
          "after rendering, the compact action targets the exact visible "
          "replacement request");
}

void pendingRequestTextBoundaries() {
  bool inspected = false;
  bool plainText = false;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    inspected = true;
    const auto labels = dialog->findChildren<QLabel *>();
    const auto command = std::ranges::find_if(labels, [](QLabel *label) {
      return label &&
             label->text().contains(QStringLiteral("<b>untrusted command</b>"));
    });
    plainText =
        command != labels.end() && (*command)->textFormat() == Qt::PlainText;
    dialog->reject();
  });
  const PendingRequestDescriptor command =
      dialogRequest(PendingRequestKind::CommandApproval,
                    {{"command", "<b>untrusted command</b>"}});
  static_cast<void>(PendingRequestDialog::present(command, nullptr));

  bool plainUrl = false;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    plainUrl = std::ranges::any_of(
        dialog->findChildren<QLabel *>(), [](QLabel *label) {
          return label && label->textFormat() == Qt::PlainText &&
                 label->text().contains(QStringLiteral(
                     "https://example.invalid/\"><img src=x>")) &&
                 !label->openExternalLinks();
        });
    dialog->reject();
  });
  const PendingRequestDescriptor elicitation =
      dialogRequest(PendingRequestKind::McpElicitation,
                    {{"url", "https://example.invalid/\"><img src=x>"}});
  static_cast<void>(PendingRequestDialog::present(elicitation, nullptr));

  require(inspected && plainText,
          "server-provided request text is rendered literally");
  require(plainUrl,
          "the bounded MCP URL is literal text rather than active markup");
}

void inspectorCatalogRefreshUsesTheExistingWorker(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    ShellWidget shell(session);
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    auto* inspector = dynamic_cast<middle::InspectorPane*>(shell.findChild<QFrame*>("inspector"));
    auto* refresh = shell.findChild<QPushButton*>("inspectorRefreshCatalogs");
    require(inspector && refresh, "Inspector exposes a catalog refresh command");
    if (inspector && refresh) {
        inspector->tabs()->setCurrentIndex(4);
        require(spinUntil([&] { return refresh->isVisible(); }), "catalog refresh has visible native hit geometry");
        static_cast<void>(takeQtMessages(channels));
        refresh->click();
        const auto messages = takeQtMessages(channels);
        require(std::ranges::count_if(messages, [](const auto& message) {
            const auto* action = std::get_if<RuntimeAction>(&message);
            return action && action->kind == RuntimeActionKind::RefreshCatalogs && action->payload.empty();
        }) == 1, "one native click sends one catalog refresh through the existing runtime action");
    }
}

void mcpDismissalDoesNotAuthorCancellation() {
    const auto request = dialogRequest(PendingRequestKind::McpElicitation,
                                       {{"mode", "form"},
                                        {"requestedSchema", {{"type", "object"}, {"properties", nlohmann::json::object()}}}});
    QTimer::singleShot(0, [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        require(dialog, "MCP review opens for dismissal");
        if (dialog) {
            dialog->close();
        }
    });
    require(!PendingRequestDialog::present(request, nullptr), "window dismissal authors no MCP action");
    QTimer::singleShot(0, [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        require(dialog, "MCP review opens for Escape");
        if (dialog) {
            QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(dialog, &escape);
        }
    });
    require(!PendingRequestDialog::present(request, nullptr), "Escape dismisses without a protocol cancellation");
}

void mcpReviewClosesWithItsAuthoritativeRequest(Configuration& configuration) {
    for (const std::string event : {"resolved", "disconnected", "validation"}) {
        const bool disconnect = event == "disconnected";
        const bool validating = event == "validation";
        FrontendSession session(configuration);
        auto& channels = FrontendSessionTestPeer::channels(session);
        WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
        ShellWidget shell(session);
        shell.resize(1500, 850);
        shell.show();
        makeReady(worker);
        applyThread(worker, "mcp-owner", "MCP owner");
        const auto envelope = Value::Object{{"threadId", "mcp-owner"},
                                            {"serverName", "showcase-stdio"},
                                            {"mode", "form"},
                                            {"message", "Choose a label"},
                                            {"requestedSchema",
                                             Value::Object{{"type", "object"},
                                                           {"properties", Value::Object{{"label", Value::Object{{"type", "string"}, {"maxLength", 1}}}}},
                                                           {"required", Value::Array{"label"}}}}};
        const auto first = worker.applyDetailed(
            {DecodedMessageKind::ServerRequest, "mcpServer/elicitation/request", ProtocolRequestId("first"), envelope});
        const auto second = worker.applyDetailed(
            {DecodedMessageKind::ServerRequest, "mcpServer/elicitation/request", ProtocolRequestId("second"), envelope});
        auto* review = shell.findChild<QPushButton*>("pendingRequestReviewButton");
        require(first.primary && second.primary && spinUntil([&] {
                    return review && review->isVisible() && review->isEnabled();
                }),
                "independent MCP requests reach the native Review action");
        static_cast<void>(takeQtMessages(channels));
        bool opened = false;
        bool warningShown = false;
        bool forcedClose = false;
        QTimer watchdog;
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog, &QTimer::timeout, [&] {
            forcedClose = true;
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (dialog) {
                dialog->reject();
            }
        });
        QTimer::singleShot(0, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            opened = dialog && dialog->findChild<QPlainTextEdit*>("mcpField:label");
            if (disconnect) {
                static_cast<void>(worker.transportEvent("disconnected", "connection closed"));
            } else if (validating && opened) {
                auto* editor = dialog->findChild<QPlainTextEdit*>("mcpField:label");
                editor->setPlainText("too long");
                QTimer::singleShot(0, [&] {
                    auto* warning = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                    warningShown = warning && warning->windowTitle() == "Invalid response";
                    static_cast<void>(worker.resolveInteraction(first.primary));
                });
                dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
            } else {
                static_cast<void>(worker.resolveInteraction(first.primary));
            }
        });
        watchdog.start(1500);
        if (review && first.primary && second.primary) {
            review->click();
        }
        watchdog.stop();
        require(opened && !forcedClose && !QApplication::activeModalWidget() && (!validating || warningShown),
                validating ? "request resolution closes its validation warning and review without a response"
                : disconnect ? "connection closure dismisses the exact MCP review"
                             : "server resolution dismisses the exact MCP review");
        auto responses = takeQtMessages(channels);
        require(std::ranges::none_of(responses,
                                     [](const auto& message) {
                                         const auto* action = std::get_if<NodeAction>(&message);
                                         return action && action->kind == NodeActionKind::ResolveInteraction;
                                     }),
                "terminal request cleanup never authors a Cancel response");
        if (!disconnect) {
            require(spinUntil([&] {
                        return review && review->isVisible() && review->isEnabled();
                    }),
                    "resolving one parallel request leaves the other actionable");
            QTimer::singleShot(0, [] {
                auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                auto* buttons = dialog ? dialog->findChild<QDialogButtonBox*>() : nullptr;
                require(buttons, "the other parallel request opens independently");
                if (buttons) {
                    buttons->button(QDialogButtonBox::Cancel)->click();
                }
            });
            if (review) {
                review->click();
            }
            responses = takeQtMessages(channels);
            require(std::ranges::count_if(responses,
                                          [&](const auto& message) {
                                              const auto* action = std::get_if<NodeAction>(&message);
                                              return action && action->kind == NodeActionKind::ResolveInteraction &&
                                                     action->target == second.primary &&
                                                     exactStringFromValue(valueMember(action->payload, "choice")) == "cancel";
                                          }) == 1,
                    "explicit Cancel targets the remaining parallel request exactly once");
        }
    }
}

void mcpReviewLabelFormPreservesProtocolActions() {
    const QString originalStyle = qApp->styleSheet();
    qApp->setStyleSheet(UiStyle::applicationStyleSheet());
    std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/frontend-presentation.json");
    const auto fixture = nlohmann::json::parse(input);
    const auto entry = std::ranges::find_if(fixture.at("pendingRequestCases"), [](const auto& value) {
        return value.at("id") == "mcp-required-review-label-live-envelope";
    });
    require(entry != fixture.at("pendingRequestCases").end(), "review-label contract exists");
    if (entry != fixture.at("pendingRequestCases").end()) {
        auto raw = entry->at("raw");
        const auto live = qEnvironmentVariable("CODEXUI_MCP_LIVE_REQUEST");
        if (!live.isEmpty()) {
            std::ifstream liveInput(live.toStdString());
            const auto request = nlohmann::json::parse(liveInput);
            raw.update(request);
        }
        for (const std::string choice : {"accept", "decline", "cancel"}) {
            const auto request = dialogRequest(PendingRequestKind::McpElicitation, raw);
            QTimer::singleShot(0, [&] {
                auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                require(dialog, "review.label opens CodexUI's actual MCP dialog");
                if (dialog) {
                    auto* editor = dialog->findChild<QPlainTextEdit*>("mcpField:label");
                    auto* decision = dialog->findChild<QComboBox*>();
                    auto* buttons = dialog->findChild<QDialogButtonBox*>();
                    require(editor && decision && buttons && decision->findData("accept") >= 0,
                            "supported form exposes Accept and a named editable label control");
                    if (editor && decision && buttons) {
                        editor->setFocus();
                        editor->clear();
                        for (const auto character : QStringLiteral("test")) {
                            QKeyEvent key(QEvent::KeyPress, character.toUpper().unicode(), Qt::NoModifier, QString(character));
                            QApplication::sendEvent(editor, &key);
                        }
                        decision->setCurrentIndex(decision->findData(QString::fromStdString(choice)));
                        const auto directory = qEnvironmentVariable("CODEXUI_MCP_FORM_EVIDENCE");
                        if (!directory.isEmpty()) {
                            require(dialog->grab().save(directory + "/" + QString::fromStdString(choice) + "-dpr-" +
                                                        QString::number(dialog->devicePixelRatioF()) + ".png"),
                                    "actual form dialog evidence saved");
                        }
                        buttons->button(choice == "cancel" ? QDialogButtonBox::Cancel : QDialogButtonBox::Ok)->click();
                    } else {
                        dialog->reject();
                    }
                }
            });
            const auto authored = PendingRequestDialog::present(request, nullptr);
            require(authored && authored->choice == choice, "the real dialog preserves accept, decline and cancel distinctly");
            if (authored) {
                const auto response = PendingRequestPolicy::responseForSubmission(request.kind, raw, *authored);
                require(response && std::holds_alternative<nlohmann::json>(*response),
                        "the existing response policy encodes the authored action");
                if (response && std::holds_alternative<nlohmann::json>(*response)) {
                    const auto& result = std::get<nlohmann::json>(*response);
                    require(result.at("action") == choice && (choice == "accept" ? result.at("content") == nlohmann::json{{"label", "test"}}
                                                                                 : result.at("content").is_null()),
                            "elicitation wire result contains exactly the accepted label or a non-accept action");
                    const auto directory = qEnvironmentVariable("CODEXUI_MCP_FORM_RESPONSES");
                    if (!directory.isEmpty()) {
                        std::ofstream output(directory.toStdString() + "/" + choice + ".json");
                        output << result.dump(2);
                    }
                }
            }
        }
    }
    qApp->setStyleSheet(originalStyle);
}

void mcpPrimitiveFormCollectsTypedValues() {
    std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/frontend-presentation.json");
    const auto fixture = nlohmann::json::parse(input);
    const auto entry = std::ranges::find_if(fixture.at("pendingRequestCases"), [](const auto& value) {
        return value.at("id") == "mcp-required-primitive-values";
    });
    require(entry != fixture.at("pendingRequestCases").end(), "primitive form contract exists");
    if (entry != fixture.at("pendingRequestCases").end()) {
        const auto request = dialogRequest(PendingRequestKind::McpElicitation, entry->at("raw"));
        const auto expected = entry->at("submissions")[0].at("input");
        const PendingRequestSubmission retained{"accept", expected, nullptr};
        QTimer::singleShot(0, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            require(dialog, "primitive form opens the real dialog");
            if (dialog) {
                auto* active = dialog->findChild<QCheckBox*>("mcpField:active");
                auto* count = dialog->findChild<QLineEdit*>("mcpField:count");
                auto* ratio = dialog->findChild<QLineEdit*>("mcpField:ratio");
                auto* priority = dialog->findChild<QComboBox*>("mcpField:priority");
                auto* tags = dialog->findChild<QListWidget*>("mcpField:tags");
                auto* comment = dialog->findChild<QPlainTextEdit*>("mcpField:comment");
                auto* buttons = dialog->findChild<QDialogButtonBox*>();
                require(active && count && ratio && priority && tags && comment && buttons,
                        "each primitive uses a labelled editable control");
                if (active && count && ratio && priority && tags && comment && buttons) {
                    require(!active->isChecked() && count->text() == "3" && ratio->text() == "0.5" &&
                                priority->currentData().toString() == "normal" && priority->currentText() == "Normal" &&
                                tags->item(1)->checkState() == Qt::Checked && !comment->isEnabled(),
                            "retained typed input and omitted optional values restore faithfully");
                    buttons->button(QDialogButtonBox::Ok)->click();
                } else {
                    dialog->reject();
                }
            }
        });
        const auto response = PendingRequestDialog::present(request, nullptr, &retained);
        require(response && response->choice == "accept" && response->input == expected,
                "booleans, integers, fractional numbers, selections and arrays preserve their wire types");
    }
}

void mcpApprovalMetadataKeepsAuthoredChoices() {
    std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/frontend-presentation.json");
    const auto fixture = nlohmann::json::parse(input);
    const auto entry = std::ranges::find_if(fixture.at("pendingRequestCases"), [](const auto& value) {
        return value.at("id") == "mcp-browser-upload-extension-metadata";
    });
    require(entry != fixture.at("pendingRequestCases").end(), "the browser-upload regression fixture exists");
    if (entry != fixture.at("pendingRequestCases").end()) {
        const auto request = dialogRequest(PendingRequestKind::McpElicitation, entry->at("raw"));
        for (const auto& attempt : entry->at("submissions")) {
            const QString choice = QString::fromStdString(attempt.at("choice").get<std::string>());
            QTimer::singleShot(0, [&] {
                auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                require(dialog, "MCP approval opens its real dialog");
                if (dialog) {
                    auto* decision = dialog->findChild<QComboBox*>();
                    auto* buttons = dialog->findChild<QDialogButtonBox*>();
                    require(decision && decision->count() == 4, "MCP upload approval offers Accept, session, always, and Cancel");
                    require(std::ranges::none_of(dialog->findChildren<QLabel*>(),
                                                 [](auto* label) {
                                                     return label->text().contains("must-not-be-displayed") ||
                                                            label->text().contains("Omitted for display");
                                                 }),
                            "private metadata stays hidden without declaring the approval context incomplete");
                    if (decision && buttons) {
                        const int wanted = decision->findData(choice);
                        require(wanted >= 0, "each advertised approval decision is selectable");
                        decision->setFocus(Qt::TabFocusReason);
                        auto* scroll = dialog->findChild<QScrollArea*>();
                        require(spinUntil([&] {
                                    return decision->hasFocus() && scroll &&
                                           scroll->viewport()->rect().contains(
                                               QRect(decision->mapTo(scroll->viewport(), QPoint{}), decision->size()));
                                }),
                                "the focused approval control stays visible at every display scale");
                        QKeyEvent home(QEvent::KeyPress, Qt::Key_Home, Qt::NoModifier);
                        QApplication::sendEvent(decision, &home);
                        for (int index = 0; index < wanted; ++index) {
                            QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
                            QApplication::sendEvent(decision, &down);
                        }
                        require(decision->currentData().toString() == choice, "approval choices work with keyboard navigation");
                        const QString evidence = qEnvironmentVariable("CODEXUI_MCP_APPROVAL_EVIDENCE");
                        if (choice == "accept" && !evidence.isEmpty()) {
                            require(dialog->grab().save(evidence), "MCP approval dialog screenshot is captured");
                        }
                        buttons->button(QDialogButtonBox::Ok)->click();
                    } else {
                        dialog->reject();
                    }
                }
            });
            const auto submission = PendingRequestDialog::present(request, nullptr);
            require(submission && submission->choice == choice.toStdString(), "the dialog preserves the authored MCP choice");
            if (submission) {
                const auto response = PendingRequestPolicy::responseForSubmission(request.kind, request.raw, *submission);
                require(response && std::holds_alternative<nlohmann::json>(*response) &&
                            std::get<nlohmann::json>(*response) == attempt.at("expected").at("result"),
                        "MCP dialog approval encodes exactly the selected decision and persistence scope");
            }
        }
    }
}

void pendingRequestValidationRetainsInput() {
  bool incompleteWarning = false;
  bool questionDialogRetained = false;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    const auto edits = dialog->findChildren<QPlainTextEdit*>();
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    auto *submitButton =
        buttons ? buttons->button(QDialogButtonBox::Ok) : nullptr;
    if (edits.size() != 2 || !submitButton) {
        dialog->reject();
        return;
    }
    edits.front()->setPlainText(QStringLiteral("Retained first answer\n\nSecond paragraph"));
    QTimer::singleShot(0, [&] {
      auto *warning =
          qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
      incompleteWarning = warning && warning->windowTitle() ==
                                         QStringLiteral("Incomplete response");
      if (warning)
        warning->done(QMessageBox::Ok);
    });
    submitButton->click();
    questionDialogRetained =
        dialog->isVisible() && edits.front()->toPlainText() == QStringLiteral("Retained first answer\n\nSecond paragraph");
    edits.back()->setPlainText(QStringLiteral("Second answer"));
    submitButton->click();
  });
  const PendingRequestDescriptor questions = dialogRequest(
      PendingRequestKind::UserInput,
      {{"questions",
        nlohmann::json::array({{{"id", "first"},
                                {"question", "First?"},
                                {"options", nlohmann::json::array()}},
                               {{"id", "second"},
                                {"question", "Second?"},
                                {"options", nlohmann::json::array()}}})}});
  const auto questionResponse =
      PendingRequestDialog::present(questions, nullptr);
  const bool answersPreserved =
      questionResponse && questionResponse->choice == "submit" &&
      questionResponse->input["first"]["answers"] == nlohmann::json::array({"Retained first answer\n\nSecond paragraph"}) &&
      questionResponse->input["second"]["answers"] == nlohmann::json::array({"Second answer"});

  bool invalidSchemaWarning = false;
  bool mcpDialogRetained = false;
  QTimer::singleShot(0, [&] {
      auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      require(dialog, "MCP form opens the actual request dialog");
      if (dialog) {
          auto* editor = dialog->findChild<QPlainTextEdit*>("mcpField:label");
          auto* accepted = dialog->findChild<QCheckBox*>("mcpField:accepted");
          auto* buttons = dialog->findChild<QDialogButtonBox*>();
          require(editor && accepted && buttons, "MCP schema produces editable string and boolean controls");
          if (editor && accepted && buttons) {
              dialog->activateWindow();
              editor->setFocus();
              editor->setPlainText(QString(129, 'x'));
              QTimer::singleShot(0, [&] {
                  auto* warning = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                  invalidSchemaWarning = warning && warning->windowTitle() == "Invalid response";
                  if (warning) {
                      warning->done(QMessageBox::Ok);
                  }
              });
              buttons->button(QDialogButtonBox::Ok)->click();
              spin();
              mcpDialogRetained = dialog->isVisible() && editor->toPlainText() == QString(129, 'x') && editor->hasFocus();
              editor->setPlainText("review\n\nSecond paragraph");
              accepted->setChecked(true);
              buttons->button(QDialogButtonBox::Ok)->click();
          } else {
              dialog->reject();
          }
      }
  });
  const PendingRequestDescriptor elicitation =
      dialogRequest(PendingRequestKind::McpElicitation,
                    {{"serverName", "test-server"},
                     {"threadId", "thread-a"},
                     {"environmentId", nullptr},
                     {"message", "Structured response"},
                     {"mode", "form"},
                     {"requestedSchema",
                      {{"type", "object"},
                       {"properties", {{"label", {{"type", "string"}, {"maxLength", 128}}}, {"accepted", {{"type", "boolean"}}}}},
                       {"required", nlohmann::json::array({"label", "accepted"})}}}});
  const auto mcpResponse = PendingRequestDialog::present(elicitation, nullptr);
  require(incompleteWarning && questionDialogRetained && answersPreserved,
          "incomplete questions retain the modal and prior authored answers");
  require(invalidSchemaWarning && mcpDialogRetained && mcpResponse && mcpResponse->choice == "accept" &&
              mcpResponse->input == nlohmann::json({{"label", "review\n\nSecond paragraph"}, {"accepted", true}}),
          "invalid MCP values remain editable until schema-valid authored input exists");
}

void dialogControlsHaveSemanticLabels() {
#if QT_CONFIG(accessibility)
  const auto named = [](QWidget *widget, const QString &name, QAccessible::Role role) {
    auto *accessible = widget ? QAccessible::queryAccessibleInterface(widget) : nullptr;
    if (!accessible || accessible->role() != role ||
        accessible->text(QAccessible::Name) != name)
      std::cerr << "Accessible control: expected " << name.toStdString()
                << ", observed " << (accessible ? accessible->text(QAccessible::Name).toStdString() : "<missing>")
                << '\n';
    require(accessible && accessible->role() == role &&
                accessible->text(QAccessible::Name) == name,
            "dialog control exposes its semantic accessible name and role");
  };
  FileSelectionDialog workspaceDialog(QDir::tempPath());
  named(workspaceDialog.findChild<QLineEdit*>(QStringLiteral("codexWorkspaceDirectory")),
        QStringLiteral("Proposed workspace"),
        QAccessible::EditableText);
  auto* source = workspaceDialog.findChild<QComboBox*>("selectionSource");
  require(!source && !workspaceDialog.localFiles() && workspaceDialog.selectedDirectory() == QDir::tempPath(),
          "workspace browsing is explicitly app-server-owned; local workspace selection remains unavailable");
  for (auto purpose : {NewThreadDialog::Purpose::Create, NewThreadDialog::Purpose::Fork}) {
    NewThreadDialog dialog(NewThreadDraft{QDir::tempPath(), {}, {}, {}, false}, purpose);
    QLineEdit *workspace = nullptr;
    for (auto *label : dialog.findChildren<QLabel *>())
      if (label->text() == QStringLiteral("Workspace"))
        workspace = qobject_cast<QLineEdit *>(label->buddy());
    named(workspace, QStringLiteral("Workspace"), QAccessible::EditableText);
    require(workspace && workspace->text() == QDir::tempPath(),
            "Create and Fork label the actual workspace editor without changing its value");
  }
#endif
}

void structuredRequestCaretRemainsInsideTheForm() {
    const auto request = dialogRequest(PendingRequestKind::McpElicitation,
                                       {{"serverName", "test-server"},
                                        {"threadId", "thread-a"},
                                        {"mode", "openai/form"},
                                        {"message", "Enter structured data"},
                                        {"requestedSchema", {{"type", "object"}}}});
    bool inspected = false;
    QTimer::singleShot(0, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        auto* editor = dialog->findChild<QPlainTextEdit*>();
        auto* scroll = dialog->findChild<QScrollArea*>();
        require(editor && scroll, "structured request exposes its editor and outer form");
        if (!editor || !scroll) {
            dialog->reject();
            return;
        }
        inspected = true;
        editor->setFocus();
        spin();
        const QString content = QStringLiteral("Authored α🙂 line\n").repeated(80);
        editor->setPlainText(content);
        editor->moveCursor(QTextCursor::End);
        editor->moveCursor(QTextCursor::PreviousCharacter, QTextCursor::KeepAnchor);
        const auto cursor = editor->textCursor();
        auto* document = editor->document();
        for (int pointSize : {20, 12, 16}) {
            auto font = dialog->font();
            font.setPointSize(pointSize);
            dialog->setFont(font);
            spin();
            require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
                    "font-only request reflow keeps the caret inside both viewports");
            dialog->resize(pointSize == 20 ? 520 : 620, pointSize == 20 ? 380 : 560);
            spin();
            require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
                    "request resizing preserves focused caret visibility");
            require(editor->document() == document && editor->toPlainText() == content &&
                        editor->textCursor().position() == cursor.position() && editor->textCursor().anchor() == cursor.anchor(),
                    "outer form reflow does not replace content, document or selection");
            scroll->verticalScrollBar()->setValue(0);
            spin();
            require(scroll->verticalScrollBar()->value() == 0, "request form manual scrolling is not pulled back while idle");
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            buttons->button(QDialogButtonBox::Ok)->setFocus();
            QKeyEvent backtab(QEvent::KeyPress, Qt::Key_Backtab, Qt::ShiftModifier);
            QApplication::sendEvent(dialog->focusWidget(), &backtab);
            require(editor->hasFocus() && editor->viewport()->visibleRegion().contains(editor->cursorRect()),
                    "backward traversal from the footer reveals the focused form field");
            editor->moveCursor(QTextCursor::Start);
            spin();
            require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
                    "request cursor navigation reveals the focused field again");
            editor->setTextCursor(cursor);
        }
        dialog->reject();
    });
    const auto response = PendingRequestDialog::present(request, nullptr);
    require(!response && inspected, "dismissing the exercised MCP request authors no protocol response");
}

void dialogEditorCaretFollowsGeometryOnlyWhileEditing() {
  UiStyle::DialogTextEdit editor;
  QPlainTextEdit reference;
  const QString content = QStringLiteral("Long workspace path α🙂 / line\n").repeated(60);
  for (const bool readOnly : {false, true}) {
    for (const bool focused : {false, true}) {
      for (auto *view : {static_cast<QPlainTextEdit *>(&editor), &reference}) {
        view->setReadOnly(readOnly);
        QFont font = view->font();
        font.setPointSize(16);
        view->setFont(font);
        view->resize(350, 160);
        view->setPlainText(content);
        view->show();
        view->moveCursor(QTextCursor::End);
        view->moveCursor(QTextCursor::PreviousCharacter, QTextCursor::KeepAnchor);
      }
      editor.activateWindow();
      editor.setFocus();
      spin();
      if (!focused)
        editor.clearFocus();
      const auto cursor = editor.textCursor();
      auto *document = editor.document();
      for (int size : {20, 12, 16}) {
        for (auto *view : {static_cast<QPlainTextEdit *>(&editor), &reference}) {
          QFont font = view->font();
          font.setPointSize(size);
          view->setFont(font);
          view->resize(size == 20 ? 310 : 350, size == 20 ? 100 : 160);
        }
        spin();
        require(editor.toPlainText() == content && editor.document() == document &&
                    editor.textCursor().position() == cursor.position() &&
                    editor.textCursor().anchor() == cursor.anchor(),
                "dialog editor reflow preserves text, document and selection");
        if (focused && !readOnly)
          require(editor.viewport()->rect().contains(editor.cursorRect()),
                  "focused dialog caret remains visible after font and resize");
        else
          require(editor.verticalScrollBar()->value() == reference.verticalScrollBar()->value(),
                  "inactive and read-only dialog reflow retains native scrolling");
      }
      editor.verticalScrollBar()->setValue(0);
      spin();
      require(editor.verticalScrollBar()->value() == 0,
              "manual dialog editor scrolling is not pulled back to the caret");
      editor.hide();
      reference.hide();
    }
  }
}

void instructionCaretRemainsVisibleInShortDialogs() {
  for (auto purpose : {NewThreadDialog::Purpose::Create, NewThreadDialog::Purpose::Fork}) {
    NewThreadDialog dialog(NewThreadDraft{QDir::tempPath(), {}, {}, {}, false}, purpose);
    dialog.resize(680, 360);
    dialog.show();
    spin();
    auto *scroll = dialog.findChild<QScrollArea *>();
    require(scroll != nullptr, "instruction form has its enclosing scroll area");
    if (!scroll)
      continue;
    for (auto *editor : dialog.findChildren<QPlainTextEdit *>()) {
      editor->setFocus();
      spin();
      editor->setPlainText(QStringLiteral("Instruction line\n").repeated(12));
      editor->moveCursor(QTextCursor::End);
      spin();
      require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
              "edited instruction caret is visible through both viewports");
      const QFont originalFont = dialog.font();
      const auto originalCursor = editor->textCursor();
      const auto originalText = editor->toPlainText();
      QFont enlargedFont = originalFont;
      enlargedFont.setPointSize(20);
      dialog.setFont(enlargedFont);
      spin();
      require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
              "font-only reflow reveals the instruction caret through both viewports");
      require(editor->hasFocus() && editor->toPlainText() == originalText &&
                  editor->textCursor().position() == originalCursor.position(),
              "font reflow preserves focus, authored text and cursor position");
      scroll->verticalScrollBar()->setValue(0);
      spin();
      require(scroll->verticalScrollBar()->value() == 0,
              "manual form scrolling is not undone by cursor visibility handling");
      dialog.setFont(originalFont);
      spin();
      require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
              "restoring the font reveals the unchanged instruction caret");
      const auto originalSize = dialog.size();
      dialog.resize(originalSize.width() - 100, originalSize.height() - 30);
      spin();
      require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
              "resize-only reflow reveals the unchanged instruction caret");
      dialog.resize(originalSize);
      editor->moveCursor(QTextCursor::Start);
      spin();
      require(editor->viewport()->visibleRegion().contains(editor->cursorRect()),
              "navigation reveals the instruction start through both viewports");
      editor->clearFocus();
      scroll->verticalScrollBar()->setValue(0);
      editor->moveCursor(QTextCursor::End);
      require(scroll->verticalScrollBar()->value() == 0,
              "an unfocused instruction editor does not move the enclosing form");
    }
  }
}

void permissionRequestDisclosure() {
  const nlohmann::json permissions = {
      {"fileSystem",
       {{"write", nlohmann::json::array({"/tmp/<untrusted>"})},
        {"entries",
         nlohmann::json::array(
             {{{"access", "read"},
               {"path", {{"type", "glob_pattern"}, {"pattern", "*.md"}}}}})}}},
      {"network", {{"enabled", true}}},
      {"futureCapability", {{"mode", "bounded"}}}};
  bool completeDisclosure = false;
  QTimer::singleShot(0, [&] {
    auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
    if (!dialog)
      return;
    QStringList displayed;
    for (QLabel *label : dialog->findChildren<QLabel *>())
      if (label)
        displayed.push_back(label->text());
    const QString all = displayed.join(QLatin1Char('\n'));
    completeDisclosure =
        all.contains(QStringLiteral("File system / write / 1: "
                                    "/tmp/<untrusted>")) &&
        all.contains(QStringLiteral("Network / enabled: Yes")) &&
        all.contains(QStringLiteral("futureCapability / mode: bounded"));
    dialog->accept();
  });
  const PendingRequestDescriptor request = dialogRequest(
      PendingRequestKind::PermissionsApproval,
      {{"permissions", permissions}, {"reason", "test disclosure"}});
  const auto response = PendingRequestDialog::present(request, nullptr);
  require(completeDisclosure,
          "permission approval discloses known and future request fields");
  require(response && response->choice == "decline" &&
              response->input.is_null() && response->metadata.is_null(),
          "an unknown or mixed permission shape remains visible but cannot be "
          "approved");
}

void turnRemovalConfirmationTargetsTheCapturedTurn(Configuration& configuration) {
    FrontendSession session(configuration);
    auto& channels = FrontendSessionTestPeer::channels(session);
    WorkerLogic worker(FrontendSessionTestPeer::graph(session), channels);
    ShellWidget shell(session);
    const QFont originalFont = QApplication::font();
    shell.setStyleSheet(UiStyle::applicationStyleSheet());
    shell.resize(1500, 850);
    shell.show();
    makeReady(worker);
    Value::Object item{{"id", "opening"},
                       {"type", "userMessage"},
                       {"content", Value::Array{Value::Object{{"type", "text"}, {"text", "Selected prompt"}}}}};
    Value::Object turn{{"id", "selected"}, {"status", "completed"}, {"items", Value::Array{Value(item)}}};
    Value::Object metadata{{"id", "turn-menu"},
                           {"name", "Menu fixture"},
                           {"historyMode", "paginated"},
                           {"ephemeral", false},
                           {"status", Value::Object{{"type", "idle"}}},
                           {"turns", Value::Array{Value(turn)}}};
    static_cast<void>(worker.apply({DecodedMessageKind::ServerNotification, "thread/started", {}, {{"thread", Value(metadata)}}}));
    markThreadReady(session, worker, "turn-menu");
    auto* list = shell.findChild<QTreeWidget*>(QStringLiteral("threadList"));
    require(spinUntil([&] {
                return threadItem(list, "turn-menu");
            }),
            "turn-menu thread is visible");
    require(selectThread(list, "turn-menu"), "turn-menu thread can be selected");
    require(spinUntil([&] {
                return shell.findChild<QToolButton*>(QStringLiteral("turnMenuButton"));
            }),
            "authoritative turn opener has a menu button");
    applyThread(worker, "other-menu-thread", "Other selection");
    markThreadReady(session, worker, "other-menu-thread");
    spin();
    static_cast<void>(takeQtMessages(channels));
    require(spinUntil([&] {
                const auto* settings = shell.findChild<QWidget*>(QStringLiteral("codexTurnSettings"));
                const auto* status = shell.findChild<QLabel*>(QStringLiteral("globalStatusLabel"));
                return settings && settings->isEnabled() && status && status->text() == QStringLiteral("Ready");
            }),
            "controller selection chrome is committed before turn-menu input");
    for (int mode = 0; mode < 3; ++mode) {
        auto* button = shell.findChild<QToolButton*>(QStringLiteral("turnMenuButton"));
        auto* conversation = dynamic_cast<middle::ConversationView*>(shell.findChild<QWidget*>(QStringLiteral("conversationScroll")));
        std::cout << "turn before mode=" << mode << " commits=" << shell.property("shellRenderCommits").toULongLong()
                  << " presented=" << (conversation ? conversation->presentedThreadId() : "<missing>")
                  << " staging=" << (conversation && conversation->structuralStagingActive()) << '\n';
        const int callerLoopLevel = QThread::currentThread()->loopLevel();
        QTimer menuDriver(&shell), dialogDriver(&shell);
        menuDriver.setInterval(1);
        dialogDriver.setInterval(1);
        QObject::connect(&menuDriver, &QTimer::timeout, &shell, [&, mode] {
            if (QThread::currentThread()->loopLevel() > callerLoopLevel) {
                menuDriver.stop();
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                require(menu && menu->actions().size() == 4, "turn fork menu opens");
                if (mode != 0) {
                    QObject::connect(&dialogDriver, &QTimer::timeout, &shell, [&, mode] {
                        if (QThread::currentThread()->loopLevel() > callerLoopLevel && QApplication::activeModalWidget()) {
                            dialogDriver.stop();
                            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                            require(dialog && dialog->windowTitle() == "Fork with options", "turn fork reuses the options dialog");
                            if (dialog) {
                                if (mode == 1) {
                                    dialog->reject();
                                } else {
                                    for (auto* input : dialog->findChildren<QLineEdit*>()) {
                                        if (input->placeholderText() == "App-server directory path") {
                                            input->setText("/turn-fork-workspace");
                                        }
                                    }
                                    dialog->accept();
                                }
                            }
                        }
                    });
                    dialogDriver.start();
                }
                if (menu) {
                    menu->setActiveAction(menu->actions().at(mode == 0 ? 0 : 1));
                    std::cout << "turn fork mode=" << mode << " enabled=" << menu->actions().at(mode == 0 ? 0 : 1)->isEnabled()
                              << " commits=" << shell.property("shellRenderCommits").toULongLong()
                              << " presented=" << (conversation ? conversation->presentedThreadId() : "<missing>")
                              << " staging=" << (conversation && conversation->structuralStagingActive())
                              << " removal_reason=" << menu->actions().back()->toolTip().toStdString() << '\n';
                    QKeyEvent activate(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                    QApplication::sendEvent(menu, &activate);
                    require(!menu->isVisible(), "turn fork activation closes its popup");
                    if (menu->isVisible()) {
                        menu->close();
                    }
                }
            }
        });
        menuDriver.start();
        if (button) {
            button->click();
        }
        const auto forkMessages = takeQtMessages(channels);
        int forks = 0;
        for (const auto& message : forkMessages) {
            if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::Fork) {
                ++forks;
                require(action->target->id().canonical == "turn-menu" &&
                            exactStringFromValue(valueMember(action->payload, "lastTurnId")) == "selected" &&
                            action->payload.contains("cwd") == (mode == 2),
                        "both turn fork modes retain the selected inclusive boundary and their option semantics");
            }
        }
        require(forks == (mode == 1 ? 0 : 1), "cancelling turn fork options dispatches nothing");
        require(selectThread(list, "turn-menu"), "forking leaves the source selected until its result");
    }
    for (int scenario = 0; scenario < 5; ++scenario) {
        if (scenario == 1) {
            shell.resize(1050, 700);
            QFont enlarged = originalFont;
            enlarged.setPointSizeF(enlarged.pointSizeF() * 1.5);
            QApplication::setFont(enlarged);
            shell.setStyleSheet(UiStyle::applicationStyleSheet());
            spin();
        }
        auto* button = shell.findChild<QToolButton*>(QStringLiteral("turnMenuButton"));
        bool confirmationSeen = false;
        if (button) {
            const int callerLoopLevel = QThread::currentThread()->loopLevel();
            QTimer menuDriver(&shell), confirmationDriver(&shell);
            menuDriver.setInterval(1);
            confirmationDriver.setInterval(1);
            QObject::connect(&menuDriver, &QTimer::timeout, &shell, [&, scenario] {
                if (QThread::currentThread()->loopLevel() > callerLoopLevel) {
                    menuDriver.stop();
                    auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                    require(menu && menu->actions().size() == 4 && menu->actions().at(0)->text() == "Quick fork from here" &&
                                menu->actions().at(1)->text() == "Fork from here with options…" && menu->actions().at(2)->isSeparator() &&
                                menu->actions().back()->text() == "Remove this turn and all later turns…" &&
                                menu->actions().back()->isEnabled(),
                            "turn menu exposes both fork modes above a divider and eligible removal");
                    const QString evidence = qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR");
                    if (menu && scenario <= 1 && !evidence.isEmpty()) {
                        const QString suffix = QString::number(scenario) + QStringLiteral("-dpr-") +
                                               qEnvironmentVariable("QT_SCALE_FACTOR") + QStringLiteral(".png");
                        shell.grab().save(evidence + QStringLiteral("/turn-shell-") + suffix);
                        menu->grab().save(evidence + QStringLiteral("/turn-menu-") + suffix);
                        menu->actions().back()->setEnabled(false);
                        menu->grab().save(evidence + QStringLiteral("/turn-menu-disabled-") + suffix);
                        menu->actions().back()->setEnabled(true);
                    }
                    QObject::connect(&confirmationDriver, &QTimer::timeout, &shell, [&, scenario] {
                        if (QThread::currentThread()->loopLevel() > callerLoopLevel && QApplication::activeModalWidget()) {
                            confirmationDriver.stop();
                            auto* confirmation = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                            confirmationSeen =
                                confirmation && confirmation->windowTitle() == "Remove conversation history?" &&
                                confirmation->text().contains("File changes and commands already performed will not be undone.") &&
                                confirmation->defaultButton()->text() == "Cancel";
                            require(confirmationSeen, "confirmation discloses inclusive scope and defaults to Cancel");
                            const QString evidence = qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR");
                            if (confirmationSeen && scenario <= 1 && !evidence.isEmpty()) {
                                confirmation->grab().save(evidence + QStringLiteral("/turn-removal-confirmation-") +
                                                          QString::number(scenario) + QStringLiteral("-dpr-") +
                                                          qEnvironmentVariable("QT_SCALE_FACTOR") + QStringLiteral(".png"));
                            }
                            if (confirmation) {
                                if (scenario == 2) {
                                    require(selectThread(list, "other-menu-thread"),
                                            "selection can change while confirmation retains its original target");
                                } else if (scenario == 3) {
                                    static_cast<void>(worker.bridgeState("test-controller", "observer", "other", 1, "ready"));
                                } else if (scenario == 4) {
                                    static_cast<void>(worker.apply(
                                        {DecodedMessageKind::ServerNotification, "thread/deleted", {}, {{"threadId", "turn-menu"}}}));
                                }
                                for (auto* action : confirmation->buttons()) {
                                    if (action->text() == (scenario == 0 ? "Cancel" : "Remove turns")) {
                                        action->click();
                                    }
                                }
                            }
                        }
                    });
                    confirmationDriver.start();
                    if (menu) {
                        QKeyEvent activate(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                        menu->setActiveAction(menu->actions().back());
                        QApplication::sendEvent(menu, &activate);
                        require(!menu->isVisible(), "turn removal activation closes its popup");
                        if (menu->isVisible()) {
                            menu->close();
                        }
                    }
                }
            });
            menuDriver.start();
            button->click();
        }
        const auto messages = takeQtMessages(channels);
        std::vector<NodeAction> removals;
        for (const auto& message : messages) {
            if (const auto* action = std::get_if<NodeAction>(&message); action && action->kind == NodeActionKind::RevertTurn) {
                removals.push_back(*action);
            }
        }
        require(confirmationSeen && removals.size() == (scenario == 1 || scenario == 2 ? 1U : 0U),
                "turn confirmation scenario " + std::to_string(scenario) +
                    ": cancellation, changed selection, lost authority and retired targets preserve dispatch ownership");
        if (!removals.empty()) {
            require(removals.front().target->id() == scopedTurnNodeId("turn-menu", "selected"),
                    "confirmed action retains the captured turn identity");
        }
        if (scenario == 2) {
            require(selectThread(list, "turn-menu"), "original thread can be selected again after captured-target confirmation");
            spin();
        } else if (scenario == 3) {
            static_cast<void>(worker.bridgeState("test-controller", "controller", "test-controller", 1, "ready"));
            spin();
        }
    }
    QApplication::setFont(originalFont);
    qApp->setStyleSheet(UiStyle::applicationStyleSheet());
}

} // namespace
} // namespace codexui::codex

namespace codexui::codex {
    static void observationHandover(Configuration& configuration) {
        FrontendSession session(configuration);
        ShellWidget shell(session);
        shell.setStyleSheet(UiStyle::applicationStyleSheet());
        shell.resize(1360, 850);
        session.start(true);
        shell.show();
        auto* list = shell.findChild<QTreeWidget*>("threadList");
        const auto thread = qEnvironmentVariable("CODEXUI_OBSERVATION_THREAD").toStdString();
        const auto button = [&](QString label) {
            QPushButton* found = nullptr;
            for (auto* candidate : shell.findChildren<QPushButton*>()) {
                if (candidate->text() == label && candidate->isVisible() && candidate->isEnabled()) {
                    found = candidate;
                }
            }
            return found;
        };
        const auto click = [&](const QString& name) {
            if (spinUntil([&] { return button(name) != nullptr; }, 4000)) {
                auto* target = button(name);
                target->setFocus();
                if (name == "Resume") {
                    QKeyEvent press(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
                    QKeyEvent release(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
                    QApplication::sendEvent(target, &press);
                    QApplication::sendEvent(target, &release);
                } else {
                    const auto center = target->rect().center();
                    const auto global = target->mapToGlobal(center);
                    QMouseEvent press(QEvent::MouseButtonPress, center, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QMouseEvent release(QEvent::MouseButtonRelease, center, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(target, &press);
                    QApplication::sendEvent(target, &release);
                }
            } else {
                require(false, name.toStdString());
            }
        };
        const auto capture = [&](QWidget& widget, const QString& phase) {
            const auto directory = qEnvironmentVariable("CODEXUI_OBSERVATION_CAPTURES");
            if (!directory.isEmpty()) {
                require(widget.grab().save(directory + "/" + phase + ".png"), "capture");
            }
        };
        click("Claim control");
        require(spinUntil([&] { return button("Release control") != nullptr; }), "interactive controller acquired");
        const auto turnCount = [&] {
            std::size_t count = 0;
            if (auto read = session.nodeGraph().tryRead()) {
                const auto target = read->find({nodegraph::NodeKind::Thread, thread});
                if (target) {
                    for (const auto& turn : read->orderedNodes(nodegraph::NodeKind::Turn)) {
                        if (read->parent(turn) == target) {
                            ++count;
                        }
                    }
                }
            }
            return count;
        };
        auto* open = shell.findChild<QAction*>("externalObservations");
        if (open && list && !threadItem(list, thread)) {
            open->trigger();
            spin();
            auto* dialog = shell.findChild<QDialog*>("observationDialog");
            require(dialog != nullptr, "explicit ID lookup available");
            if (dialog) {
                dialog->findChild<QLineEdit*>("eventConversation")->setText(QString::fromStdString(thread));
                require(spinUntil([&] { return button("Load by ID") != nullptr; }, 4000), "provider ready for ID lookup");
                capture(*dialog, "load");
                click("Load by ID");
                require(spinUntil([&] { return threadItem(list, thread) != nullptr; }, 4000), "tool-only thread loaded by ID");
                require(turnCount() == 0, "ID lookup does not eagerly copy history");
                dialog->close();
                spin();
            }
        }
        require(list && threadItem(list, thread), "controller sees the same runtime conversation");
        if (list && selectThread(list, thread)) {
            require(spinUntil([&] { return turnCount() >= 2; }, 4000), "selection hydrates both real turns");
            spin();
            capture(shell, "shell");
            auto* action = shell.findChild<QAction*>("externalObservations");
            require(action && action->isEnabled(), "observation action available");
            if (action) {
                action->trigger();
                spin();
                auto* dialog = shell.findChild<QDialog*>("observationDialog");
                require(dialog && dialog->isVisible(), "observation dialog opens");
                if (dialog) {
                    const auto status = [&] { return dialog->findChild<QLabel*>("observationStatus")->text(); };
                    const auto expect = [&](const QString& message) {
                        if (!spinUntil([&] { return status().contains(message, Qt::CaseInsensitive); }, 5000)) {
                            std::cerr << "Actual observation status " << status().toStdString() << '\n';
                            require(false, message.toStdString());
                        }
                    };
                    dialog->findChild<QLineEdit*>("eventServer")->setText("mqtt");
                    dialog->findChild<QLineEdit*>("eventTopic")->setText("test/in");
                    dialog->findChild<QComboBox*>("eventPolicy")->setCurrentIndex(1);
                    if (qEnvironmentVariableIsSet("CODEXUI_OBSERVATION_LARGE")) {
                        auto font = dialog->font();
                        font.setPointSize(15);
                        dialog->setFont(font);
                        dialog->resize(480, 720);
                        spin();
                    }
                    require(spinUntil([&] { return button("Enable") != nullptr; }, 4000) && !button("Resume"),
                            "only explicit enable available before authorization");
                    const auto id = dialog->findChild<QLineEdit*>("eventConversation")->text().toStdString();
                    require(id == thread, "exact selected conversation is visible");
                    for (auto* control : dialog->findChildren<QPushButton*>()) {
                        require(control->height() >= 30 && dialog->rect().contains(control->mapTo(dialog, control->rect().center())),
                                "stable visible button hit geometry");
                    }
                    capture(*dialog, "configure");
                    QElapsedTimer latency;
                    latency.start();
                    click("Enable");
                    expect("receiving");
                    std::cout << "Enable to reception " << latency.elapsed() << " ms" << std::endl;
                    capture(*dialog, "receiving");
                    std::cout << "interactive ready" << std::endl;
                    expect("inserted 1");
                    auto* preview = dialog->findChild<QPlainTextEdit*>("eventPreview");
                    require(preview && preview->toPlainText().contains("interactive-input"), "external context preview");
                    capture(*dialog, "context");
                    click("Suspend");
                    expect("suspended");
                    require(preview->toPlainText().isEmpty() && button("Release control") && threadItem(list, thread),
                            "suspension clears external data and preserves normal conversation control");
                    capture(*dialog, "suspended");
                    click("Resume");
                    expect("receiving");
                    click("Release control");
                    require(spinUntil([&] { return button("Claim control") != nullptr; }), "interactive controller released");
                    std::cout << "interactive released" << std::endl;
                    expect("stale 1");
                    require(preview->toPlainText().isEmpty() && !button("Resume"), "no stale preview or observer resume");
                    capture(*dialog, "revoked");
                    click("Disable");
                    expect("disabled");
                    capture(*dialog, "disabled");
                    require(preview && preview->toPlainText().isEmpty(), "disabled preview cleared");
                    dialog->close();
                }
            }
        } else {
            require(false, "select the existing conversation");
        }
        session.shutdown();
    }
} // namespace codexui::codex

int main(int argc, char **argv) {
  QTemporaryDir preferences;
  codexui::codex::require(preferences.isValid(), "shell test preferences have an isolated writable directory");
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, preferences.path());
  auto* configuration = utils::Config::configRoot.newSubCommand<codexui::codex::Configuration>();
  QApplication application(argc, argv);
  core::SNodeC::init(argc, argv);

  using namespace codexui::codex;
  const bool scrollOnly = qEnvironmentVariableIsSet("CODEXUI_TEST_SUBMIT_SCROLL_ONLY");
  const bool selectionOnly = qEnvironmentVariableIsSet("CODEXUI_TEST_SELECTION_ONLY");
  const bool routingOnly = qEnvironmentVariableIsSet("CODEXUI_TEST_ROUTING_ONLY");
  const bool handover = qEnvironmentVariableIsSet("CODEXUI_OBSERVATION_THREAD");
  const bool inspectionOnly = handover || scrollOnly || selectionOnly || routingOnly || qEnvironmentVariableIsSet("CODEXUI_TEST_INSPECTION_ONLY") ||
                              qEnvironmentVariableIsSet("CODEXUI_TEST_MCP_FORMS_ONLY");
  if (handover) {
      observationHandover(*configuration);
  } else if (routingOnly) {
      turnRemovalConfirmationTargetsTheCapturedTurn(*configuration);
      conversationPresentationBurstIsFrameBounded(*configuration);
      requestAncestorMoveRetainsVisibleInteractionIdentity(*configuration);
  } else if (selectionOnly) {
      contendedUserSelectionKeepsTheLatestVisibleRow(*configuration);
  } else if (qEnvironmentVariableIsSet("CODEXUI_TEST_MCP_FORMS_ONLY")) {
      inspectorCatalogRefreshUsesTheExistingWorker(*configuration);
      mcpDismissalDoesNotAuthorCancellation();
      mcpReviewClosesWithItsAuthoritativeRequest(*configuration);
      openRequestTracksAuthorityAndRetirement(*configuration);
      mcpReviewLabelFormPreservesProtocolActions();
      mcpPrimitiveFormCollectsTypedValues();
      pendingRequestValidationRetainsInput();
  } else if (scrollOnly) {
      promptSubmissionResumesFollowing(*configuration);
  } else if (inspectionOnly) {
      inspectionAcknowledgementsRequireVisibleResultInput(*configuration);
      saturatedInspectionPreservesIndependentResults(*configuration);
  } else {
      workspaceActionsRetainPresentedAndTargetThreadOwnership(*configuration);
  }
  if (!inspectionOnly && !qEnvironmentVariableIsSet("CODEXUI_TEST_WORKSPACE_ONLY")) {
      projectGapResizingUsesTheRealShell(*configuration);
  }
  if (!inspectionOnly && !qEnvironmentVariableIsSet("CODEXUI_TEST_WORKSPACE_ONLY") &&
      !qEnvironmentVariableIsSet("CODEXUI_TEST_PROJECT_RESIZE_ONLY")) {
      turnRemovalConfirmationTargetsTheCapturedTurn(*configuration);
      tokenUsageUpdatesBothShellSurfaces(*configuration);
      timestampDetailsUseExistingShell(*configuration);
      graphNotificationsPrecedeRetirementRelease(*configuration);
      massRetirementIsSliced(*configuration);
      selectedRemovalUnbindsBeforeWorkerRetirement(*configuration);
      settingsDraftsRetireWithProviderAndThreadIncarnations(*configuration);
      delayedRetirementCannotEraseRecreatedThread(*configuration);
      slicedProviderRetirementPreservesFreshSelection(*configuration);
      applicationFontChangeRegeneratesUiGeometry(*configuration);
      splitterHandleDrivesInteractiveConversationResize(*configuration);
      removedAffectedOptimisticRetryDoesNotReadReleasedNode(*configuration);
      typedActionsAreExactOnceAndBounded(*configuration);
      qtHeartbeatSurvivesLargeInboundTraffic(*configuration);
      conversationPresentationBurstIsFrameBounded(*configuration);
      threadPresentationBurstYieldsBetweenRows(*configuration);
      promptSubmissionResumesFollowing(*configuration);
      graphBackedShellPreservesDraftsAndPrompts(*configuration);
      conversationProjectionRetriesWithoutAnotherGraphNotification(*configuration);
      initialHydrationRetainsAllLoadedRowsWithBoundedResidency(*configuration);
      completedLiveAgentAppearsWithoutThreadReselection(*configuration);
      completedAnswerSurvivesAnOlderConversationSnapshot(*configuration);
      threadSwitchStagesTheCompleteReplacement(*configuration);
      cachedThreadSwitchCompletesWithoutProviderTraffic(*configuration);
      cachedSelectionSurvivesAQueuedProjectionRetry(*configuration);
      threadSwitchPreservesNestedInspectorPaging(*configuration);
      inactiveThreadNeverReactivatesAStaleTurn(*configuration);
      reloadAndReconnectHydrationStayExplicit(*configuration);
      connectionCapabilitiesRefreshOpenThreadActions(*configuration);
      forkActionsExposeLineageAndAdvancedOptions(*configuration);
      subscriptionActionsKeepTheConversationVisible(*configuration);
      backgroundGraphChangesDoNotRefreshSelectedConversation(*configuration);
      groupedStatusNotificationsRefreshAncestors(*configuration);
      inspectionAcknowledgementsRequireVisibleResultInput(*configuration);
      saturatedInspectionPreservesIndependentResults(*configuration);
      optimisticDraftUsesOneTypedCreateAction(*configuration);
      optimisticDraftUsesOneTypedCreateAction(*configuration, true);
      optimisticDraftUsesOneTypedCreateAction(*configuration, true, true);
      emptyOptimisticDraftIsAbandonedOnThreadSelection(*configuration);
      contendedUserSelectionKeepsTheLatestVisibleRow(*configuration);
      secondNewThreadIsGuardedWhileCreationIsInFlight(*configuration);
      providerResetKeepsInFlightCreationGuard(*configuration);
      optimisticCreationDoesNotOverrideLaterNavigation(*configuration);
      for (const bool navigateAway : {false, true}) {
          for (const bool notificationFirst : {false, true}) {
              for (const bool contended : {false, true}) {
                  createdThreadSelectionSurvivesRescan(*configuration, navigateAway, notificationFirst, contended);
              }
              createdThreadSelectionSurvivesRescan(*configuration, navigateAway, notificationFirst, false, true);
          }
      }
      optimisticCreationIgnoresAnotherCreationCorrelation(*configuration);
      promptDraftsFollowVisibleThreadSelection(*configuration);
      saturatedShellKeepsTheEditorDraft(*configuration);
      saturatedRenameRetainsAuthoredName(*configuration);
      modalThreadActionCannotOutliveItsExactTarget(*configuration);
      saturatedWorkerEffectsKeepNewestUiState(*configuration);
      saturatedInteractionRetainsAuthoredInput(*configuration);
      recoveryOnlyPromptRestoresToComposer(*configuration);
      providerNoticesReachTheTransientSurface(*configuration);
      failedHydrationKeepsTheEditorDraft(*configuration);
      hiddenInspectorRequestsRetireWithTheirExactInteraction(*configuration);
      requestAncestorMoveRetainsVisibleInteractionIdentity(*configuration);
      reverseInteractionCarriesOnlyAuthoredResponse(*configuration);
      openRequestTracksAuthorityAndRetirement(*configuration);
      compactAttentionKeepsExactVisibleTarget(*configuration);
      pendingRequestTextBoundaries();
      mcpApprovalMetadataKeepsAuthoredChoices();
      inspectorCatalogRefreshUsesTheExistingWorker(*configuration);
      mcpDismissalDoesNotAuthorCancellation();
      mcpReviewClosesWithItsAuthoritativeRequest(*configuration);
      mcpReviewLabelFormPreservesProtocolActions();
      mcpPrimitiveFormCollectsTypedValues();
      pendingRequestValidationRetainsInput();
      dialogControlsHaveSemanticLabels();
      structuredRequestCaretRemainsInsideTheForm();
      dialogEditorCaretFollowsGeometryOnlyWhileEditing();
      instructionCaretRemainsVisibleInShortDialogs();
      permissionRequestDisclosure();
  }

  if (failures != 0) {
      std::cerr << failures << " shell integration assertion(s) failed\n";
  } else {
      std::cout << "Shell typed nodegraph integration test passed\n";
  }
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
