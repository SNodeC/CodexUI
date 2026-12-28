// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/nodegraph/WorkerLogic.h"

#include "codex/nodegraph/PromptText.h"

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <unordered_set>
#include <utility>

namespace codexui::nodegraph {

    void WorkerLogic::instructionHistory(const NodeRef& thread, Value::Object history) {
        auto write = graph_.write();
        if (thread && write.find(thread->id()) == thread) {
            if (history.empty()) {
                write.eraseField(thread, "instructionHistory");
            } else {
                write.setField(thread, "instructionHistory", Value(std::move(history)));
            }
        }

        static_cast<void>(publish(write.finish()));
    }

    ChannelSendStatus WorkerLogic::threadSubscription(const NodeRef& thread, std::string phase, std::optional<Value::Object> options) {
        auto write = graph_.write();
        if (thread && write.find(thread->id()) == thread) {
            if (phase.empty()) {
                write.eraseField(thread, "subscriptionPhase");
            } else {
                write.setField(thread, "subscriptionPhase", Value(std::move(phase)));
            }
            if (options) {
                write.setField(thread, "resumeOptions", Value(std::move(*options)));
            } else {
                write.eraseField(thread, "resumeOptions");
            }
        }
        return publish(write.finish());
    }

    std::string threadContextChangeUnavailable(const NodeGraph::ReadAccess& read, const NodeRef& thread, NodeActionKind action) {
        std::string reason;
        const auto connection = read.find({NodeKind::Connection, "connection"});
        const auto state = thread && read.live(thread) ? read.state(thread) : nullptr;
        if (!state || thread->id().kind != NodeKind::Thread || boolFromValue(valueMember(*state, "local")) ||
            boolFromValue(valueMember(*state, "recoveryOnly"))) {
            reason = "An existing thread is required.";
        } else if (!connection || read.state(connection)->status != NodeStatus::Connected ||
                   exactStringFromValue(valueMember(*read.state(connection), "providerState")) != "ready" ||
                   exactStringFromValue(valueMember(*read.state(connection), "role")) != "controller") {
            reason = "Workspace changes require a ready provider and controller access.";
        } else if (state->status == NodeStatus::Running || read.relatedCount(thread, RelationKind::ActiveTurn) != 0) {
            reason = "Wait until the active turn completes before changing workspace.";
        } else if (action == NodeActionKind::ChangeWorkspace && valueMember(*state, "subscriptionPhase")) {
            reason = "Resume this thread before changing workspace.";
        } else if (action != NodeActionKind::ChangeWorkspace &&
                   (boolFromValue(valueMember(*state, "ephemeral")) ||
                    (state->status != NodeStatus::NotLoaded && exactStringFromValue(valueMember(*state, "path")).empty()))) {
            reason = "A persisted thread is required to unsubscribe and resume safely.";
        } else if (action != NodeActionKind::ChangeWorkspace &&
                   std::ranges::any_of(read.related(thread, RelationKind::PendingPrompt), [&read](const auto& prompt) {
                       return read.state(prompt)->status == NodeStatus::Pending || read.state(prompt)->status == NodeStatus::Running;
                   })) {
            reason = "Resolve pending prompts before changing the thread subscription.";
        } else if (exactStringFromValue(valueMember(*state, "hydrationState")) == "loading") {
            reason = "Thread context is loading; wait for app-server confirmation.";
        } else {
            for (const auto& operation : read.related(thread, RelationKind::PendingOperation)) {
                const std::string method = exactStringFromValue(valueMember(*read.state(operation), "method"));
                if (method == "thread/unsubscribe" || method == "fs/getMetadata" || method == "thread/inject_items") {
                    reason = "Wait for the pending subscription operation.";
                } else if (method == "thread/resume") {
                    reason = "Thread context is loading; wait for app-server confirmation.";
                } else if (method == "thread/settings/update") {
                    reason = "Workspace change pending app-server confirmation.";
                } else if (method == "thread/revert") {
                    reason = "Wait for history removal to finish before changing workspace.";
                }
            }
        }
        return reason;
    }

    std::string threadRevertUnavailable(const NodeGraph::ReadAccess& read, const NodeRef& turn) {
        std::string reason;
        const NodeRef thread = turn && read.live(turn) && turn->id().kind == NodeKind::Turn ? read.parent(turn) : NodeRef{};
        const auto state = thread ? read.state(thread) : nullptr;
        const auto connection = read.find({NodeKind::Connection, "connection"});
        if (!state || boolFromValue(valueMember(*state, "local")) || boolFromValue(valueMember(*state, "recoveryOnly")) ||
            boolFromValue(valueMember(*read.state(turn), "local"))) {
            reason = "The selected turn is no longer available.";
        } else if (!connection || read.state(connection)->status != NodeStatus::Connected ||
                   exactStringFromValue(valueMember(*read.state(connection), "providerState")) != "ready" ||
                   exactStringFromValue(valueMember(*read.state(connection), "role")) != "controller") {
            reason = "Removing turns requires a ready provider and controller access.";
        } else if (boolFromValue(valueMember(*state, "ephemeral")) ||
                   exactStringFromValue(valueMember(*state, "historyMode")) != "paginated") {
            reason = "Only persistent threads with paginated history support removing turns.";
        } else if (state->status == NodeStatus::Running || read.relatedCount(thread, RelationKind::ActiveTurn) != 0) {
            reason = "Wait until the active turn completes before removing turns.";
        } else if (valueMember(*state, "subscriptionPhase") || exactStringFromValue(valueMember(*state, "hydrationState")) != "ready" ||
                   boolFromValue(valueMember(*state, "historyStale")) || read.relatedCount(thread, RelationKind::PendingOperation) != 0) {
            reason = "Wait for thread operations and history loading to finish.";
        } else {
            for (const NodeRef& prompt : read.related(thread, RelationKind::PendingPrompt)) {
                if (read.state(prompt)->status != NodeStatus::Failed) {
                    reason = "Wait for pending prompts to finish before removing turns.";
                }
            }
        }
        return reason;
    }

    ChannelSendStatus WorkerLogic::filesystemState(std::string key, Value::Object fields) {
        auto write = graph_.write();
        auto node = write.find({NodeKind::Catalog, key});
        if (fields.empty()) {
            if (node) {
                write.remove(node);
            }
        } else if (node || valueMember(fields, "pending")) {
            NodeState state;
            state.fields = std::move(fields);
            write.replaceState(write.upsert({NodeKind::Catalog, std::move(key)}), std::move(state));
        }
        return publish(write.finish());
    }

ChannelSendStatus WorkerLogic::threadBrowserState(std::string key,
                                                  Value::Object fields) {
  auto write = graph_.write();
  if (fields.empty()) {
    if (const auto catalog = write.find({NodeKind::Catalog, key}))
      write.remove(catalog);
    return publish(write.finish());
  }
  const auto method = exactStringFromValue(valueMember(fields, "method"));
  const auto truth = [&](std::string_view name) {
    const auto *value = valueMember(fields, name);
    return value && value->asBool() && *value->asBool();
  };
  if ((method == "project/list" || method == "threadSection/list") &&
      truth("loaded") && !truth("pending") && !truth("hasMore") &&
      exactStringFromValue(valueMember(fields, "error")).empty()) {
    std::unordered_set<std::string> present;
    const auto *ids = valueMember(fields, "ids");
    if (ids && ids->asArray())
      for (const auto &id : *ids->asArray())
        present.insert(exactStringFromValue(&id));
    const auto *previous = valueMember(fields, "previousIds");
    const auto boundary =
        unsignedIntegerFromValue(valueMember(fields, "startedAt")).value_or(0);
    if (previous && previous->asArray())
      for (const auto &value : *previous->asArray()) {
        const std::string id = exactStringFromValue(&value);
        if (present.contains(id))
          continue;
        const auto node =
            write.find({method == "project/list" ? NodeKind::Project
                                                 : NodeKind::ThreadSection,
                        id});
        if (node && write.changedRevision(node) <= boundary)
          removeThreadGroup(write, node);
      }
  }
  const auto catalog = write.upsert({NodeKind::Catalog, std::move(key)});
  NodeState state;
  state.fields = std::move(fields);
  write.replaceState(catalog, std::move(state));
  return publish(write.finish());
}
namespace {

std::string stringField(const NodeState &state, std::string_view name) {
  return exactStringFromValue(valueMember(state, name));
}

std::uint64_t unsignedField(const NodeState &state, std::string_view name) {
  const Value *value = valueMember(state, name);
  const std::uint64_t *number = value ? value->asUInt64() : nullptr;
  return number ? *number : 0;
}

std::optional<std::int64_t> integerField(const NodeState &state,
                                         std::string_view name) {
  return signedIntegerFromValue(valueMember(state, name));
}

std::string objectString(const Value::Object &object, std::string_view name) {
  return exactStringFromValue(valueMember(object, name));
}

bool isProviderNotice(const DecodedMessage &message) {
  if (message.kind != DecodedMessageKind::ServerNotification)
    return false;
  const std::string_view method = message.method;
  return method == "error" || method == "warning" ||
         method == "guardianWarning" || method == "deprecationNotice" ||
         method == "configWarning" || method == "windows/worldWritableWarning";
}

std::string providerNoticeText(const DecodedMessage &message) {
  std::string text = objectString(message.payload, "message");
  if (text.empty())
    text = objectString(message.payload, "detail");
  if (text.empty()) {
    const Value *error = valueMember(message.payload, "error");
    if (const Value::Object *object = error ? error->asObject() : nullptr)
      text = objectString(*object, "message");
  }
  return text.empty() ? message.method : text;
}

bool isLocalPrompt(const NodeState &state) {
  return stringField(state, "type") == "localPrompt";
}

bool isLocalShell(const NodeRef &node) {
  return node && (node->id().canonical.starts_with("local-thread:") ||
                  node->id().canonical.starts_with("local-turn:") ||
                  node->id().canonical.starts_with("local-recovery-thread:") ||
                  node->id().canonical.starts_with("local-recovery-turn:"));
}

Value attachmentSummaries(const std::vector<Attachment> &attachments) {
  Value::Array summaries;
  summaries.reserve(attachments.size());
  for (const Attachment &attachment : attachments) {
    summaries.emplace_back(
        Value::Object{{"path", Value(attachment.path)},
                      {"displayName", Value(attachment.displayName)},
                      {"mimeType", Value(attachment.mimeType)}});
  }
  return Value(std::move(summaries));
}

std::optional<Value::Object> takeObject(Value::Object &source,
                                        std::string_view name) {
  const auto found = source.find(name);
  if (found == source.end() || !found->second.asObject())
    return std::nullopt;
  Value::Object result = std::move(*found->second.asObject());
  source.erase(found);
  return result;
}

std::string takeString(Value::Object &source, std::string_view name) {
  const auto found = source.find(name);
  if (found == source.end() || !found->second.asString())
    return {};
  std::string result = std::move(*found->second.asString());
  source.erase(found);
  return result;
}

NodeRef containingThread(NodeGraph::WriteAccess &write, NodeRef node) {
  while (node && node->id().kind != NodeKind::Thread)
    node = write.parent(node);
  return node;
}

NodeState initialConnectionState() {
  return NodeState{NodeStatus::Unknown,
                   {{"transportState", Value(std::string{})},
                    {"transportDetail", Value(std::string{})},
                    {"connectionGeneration", Value(std::uint64_t{0})},
                    {"connectionId", Value(std::string{})},
                    {"role", Value(std::string{})},
                    {"controllerConnectionId", Value(std::string{})},
                    {"providerGeneration", Value(std::uint64_t{0})},
                    {"providerState", Value(std::string{})},
                    {"providerDetail", Value(std::string{})},
                    {"settings", Value(Value::Object{})}}};
}

NodeRef connectionNode(NodeGraph::WriteAccess &write) {
  if (NodeRef connection = write.find({NodeKind::Connection, "connection"}))
    return connection;
  return write.upsert({NodeKind::Connection, "connection"},
                      initialConnectionState());
}

WorkerGenerations connectionGenerations(NodeGraph::WriteAccess &write) {
  const NodeRef connection = write.find({NodeKind::Connection, "connection"});
  if (!connection)
    return {};
  const std::shared_ptr<const NodeState> state = write.state(connection);
  return {unsignedField(*state, "connectionGeneration"),
          unsignedField(*state, "providerGeneration")};
}

NodeStatus transportStatus(std::string_view state) {
  if (state == "connected")
    return NodeStatus::Connected;
  if (state == "connecting" || state == "retrying")
    return NodeStatus::Pending;
  if (state == "disconnected" || state == "failure")
    return NodeStatus::Disconnected;
  return NodeStatus::Unknown;
}

void clearBridgeFields(NodeGraph::WriteAccess &write, const NodeRef &connection,
                       bool clearProviderGeneration) {
  write.setField(connection, "connectionId", Value(std::string{}));
  write.setField(connection, "role", Value(std::string{}));
  write.setField(connection, "controllerConnectionId", Value(std::string{}));
  write.eraseField(connection, "sharedControl");
  if (clearProviderGeneration)
    write.setField(connection, "providerGeneration", Value(std::uint64_t{0}));
  write.setField(connection, "providerState", Value(std::string{}));
  write.setField(connection, "providerDetail", Value(std::string{}));
}

} // namespace

WorkerLogic::WorkerLogic(NodeGraph &graph, ThreadChannels &channels) noexcept
    : graph_(graph), channels_(channels), updater_(graph) {}

ChannelSendStatus WorkerLogic::apply(DecodedMessage message) {
  return applyDetailed(std::move(message)).status;
}

WorkerApplyResult WorkerLogic::applyDetailed(DecodedMessage message) {
  if (isProviderNotice(message)) {
    const std::uint64_t serial = nextNoticeSerial_++;
    const std::string severity =
        message.method == "error" ? "error" : "warning";
    const std::string notice = providerNoticeText(message);
    message.payload.insert_or_assign("noticeSerial", Value(serial));
    message.payload.insert_or_assign("noticeText", Value(notice));
    message.payload.insert_or_assign("severity", Value(severity));
  }

  GraphChange change;
  NodeRef primary;
  {
    auto write = graph_.write();
    if (message.kind == DecodedMessageKind::ServerRequest) {
      const WorkerGenerations current = connectionGenerations(write);
      message.connectionGeneration = current.connection;
      message.providerGeneration = current.provider;
    }
    AppliedMessage applied = updater_.applyInto(write, message);
    primary = std::move(applied.primary);
    if (message.kind == DecodedMessageKind::ServerNotification && message.method == "thread/reverted") {
        const NodeRef thread = write.find({NodeKind::Thread, objectString(message.payload, "threadId")});
        for (const NodeRef& prompt : write.related(thread, RelationKind::PendingPrompt)) {
            if (write.state(prompt)->status != NodeStatus::Failed) {
                write.setField(prompt, "dispatchState", Value("failed"));
                write.setField(prompt,
                               "error",
                               Value("Conversation history changed; review this preserved prompt before retrying. Its previous delivery "
                                     "outcome may be unknown."));
                write.setField(prompt, "requiresExplicitRecovery", Value(true));
                write.setStatus(prompt, NodeStatus::Failed);
                forgetPrompt(prompt);
            }
        }
    }
    change = write.finish();
  }
  forgetRemoved(change);
  return {publish(std::move(change)), std::move(primary)};
}

void WorkerLogic::forgetRemoved(const GraphChange &change) {
  for (const NodeRef &removed : change.removed) {
    if (!removed)
      continue;
    if (removed->id().kind == NodeKind::Item &&
        removed->id().canonical.starts_with("local-prompt:"))
      forgetPrompt(removed);
    if (removed->id().kind == NodeKind::Thread) {
      promptQueues_.erase(removed.get());
      promptInFlight_.erase(removed.get());
      for (auto creating = creatingThreads_.begin();
           creating != creatingThreads_.end();) {
        if (creating->second == removed)
          creating = creatingThreads_.erase(creating);
        else
          ++creating;
      }
    }
  }
}

WorkerGenerations WorkerLogic::generations() const {
  auto write = graph_.write();
  const WorkerGenerations current = connectionGenerations(write);
  static_cast<void>(write.finish());
  return current;
}

ChannelSendStatus WorkerLogic::transportEvent(std::string state,
                                              std::string detail) {
  const bool connected = state == "connected";
  const bool clearsBridge = state == "connecting" || state == "retrying" ||
                            state == "disconnected" || state == "failure";
  const bool resetProvider =
      connected || (clearsBridge && state != "connecting");
  std::string resetReason;
  if (connected) {
    resetReason = "A new app-server connection replaced provider state";
  } else if (resetProvider) {
    resetReason =
        detail.empty() ? "The app-server connection was reset" : detail;
  }

  GraphChange change;
  std::uint64_t providerAuthorityRevision = 0;
  {
    auto write = graph_.write();
    const NodeRef connection = connectionNode(write);
    const std::uint64_t generation =
        connectionGenerations(write).connection + (connected ? 1U : 0U);
    write.setStatus(connection, transportStatus(state));
    write.setField(connection, "transportState", Value(std::move(state)));
    write.setField(connection, "transportDetail",
                   Value(connected ? std::string{} : std::move(detail)));
    write.setField(connection, "connectionGeneration", Value(generation));
    if (connected || clearsBridge)
      clearBridgeFields(write, connection, connected);
    if (resetProvider)
      providerAuthorityRevision = resetProviderDerived(write, resetReason);
    change = write.finish();
  }
  change.providerAuthorityRevision = providerAuthorityRevision;
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::bridgeState(std::string connectionId,
                                           std::string role,
                                           std::string controllerConnectionId,
                                           std::uint64_t providerGeneration,
                                           std::optional<std::string> providerState,
                                           std::string detail,
                                           std::optional<bool> sharedControl) {
    GraphChange change;
    bool resetProvider = false;
    std::uint64_t providerAuthorityRevision = 0;
    {
        auto write = graph_.write();
        const NodeRef connection = connectionNode(write);
        const std::uint64_t currentProviderGeneration = connectionGenerations(write).provider;
        if (providerState && providerGeneration < currentProviderGeneration) {
            change = write.finish();
        } else {
            resetProvider = providerState && providerGeneration > currentProviderGeneration;
            const std::string resetReason = resetProvider ? (detail.empty() ? "The provider generation changed" : detail) : std::string{};
            write.setField(connection, "connectionId", Value(std::move(connectionId)));
            if (role != "controller") {
                for (const auto& node : write.orderedNodes()) {
                    if (node->id().kind == NodeKind::Thread && valueMember(*write.state(node), "subscriptionPhase")) {
                        write.setField(node, "subscriptionPhase", Value("paused"));
                        write.eraseField(node, "resumeOptions");
                    }
                }
            }
            write.setField(connection, "role", Value(std::move(role)));
            write.setField(connection, "controllerConnectionId", Value(std::move(controllerConnectionId)));
            if (sharedControl) {
                write.setField(connection, "sharedControl", Value(*sharedControl));
            }

            if (providerState) {
                write.setField(connection, "providerGeneration", Value(providerGeneration));
                write.setField(connection, "providerState", Value(std::move(*providerState)));
                write.setField(connection, "providerDetail", Value(std::move(detail)));
            }
            if (resetProvider) {
                providerAuthorityRevision = resetProviderDerived(write, resetReason);
            }
            change = write.finish();
        }
    }
    change.providerAuthorityRevision = providerAuthorityRevision;
    return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::connectionSettings(Value::Object settings) {
  GraphChange change;
  {
    auto write = graph_.write();
    write.setField(connectionNode(write), "settings",
                   Value(std::move(settings)));
    change = write.finish();
  }
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::threadHydration(const NodeRef &thread,
                                               std::string state,
                                               std::string error) {
  GraphChange change;
  {
    auto write = graph_.write();
    updateThreadHydration(write, thread, std::move(state), std::move(error));
    change = write.finish();
  }
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::completeFork(DecodedMessage result,
                                            std::string threadId,
                                            std::string chosenName) {
  GraphChange change;
  {
    auto write = graph_.write();
    static_cast<void>(updater_.applyInto(write, result));
    const NodeRef thread = write.find({NodeKind::Thread, std::move(threadId)});
    if (thread) {
      if (!chosenName.empty()) {
        write.setField(thread, "localNameOverlay", Value(chosenName));
        write.setField(thread, "name", Value(std::move(chosenName)));
      }
      updateThreadHydration(write, thread, "ready", {});
    }
    change = write.finish();
  }
  forgetRemoved(change);
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::completeThreadHydration(DecodedMessage result,
                                                       const NodeRef &thread,
                                                       std::string state,
                                                       std::string error) {
  GraphChange change;
  {
    auto write = graph_.write();
    const AppliedMessage applied = updater_.applyInto(write, result);
    if (result.expectedNode && applied.primary == result.expectedNode) {
      if (state == "ready") {
        const Value *threadValue = valueMember(result.payload, "thread");
        const Value::Object *threadObject =
            threadValue ? threadValue->asObject() : nullptr;
        const bool matchingRead =
            result.method == "thread/read" && threadObject && thread &&
            objectString(*threadObject, "id") == thread->id().canonical;
        const bool matchingPage =
            result.method == "thread/turns/list" && thread &&
            (!valueMember(result.payload, "threadId") ||
             objectString(result.payload, "threadId") ==
                 thread->id().canonical);
        if (!matchingRead && !matchingPage) {
          state = "failed";
          if (error.empty())
            error = "Thread hydration returned a mismatched thread";
        }
      }
      if (state == "ready" && boolFromValue(valueMember(*write.state(thread), "historyStale"))) {
          state = "loading";
      }
      updateThreadHydration(write, thread, std::move(state), std::move(error));
    }
    change = write.finish();
  }
  forgetRemoved(change);
  return publish(std::move(change));
}

void WorkerLogic::updateThreadHydration(NodeGraph::WriteAccess &write,
                                        const NodeRef &thread,
                                        std::string state, std::string error) {
  if (!thread || thread->id().kind != NodeKind::Thread ||
      write.find(thread->id()) != thread)
    return;
  write.setField(thread, "hydrationState", Value(std::move(state)));
  const WorkerGenerations current = connectionGenerations(write);
  write.setField(thread, "hydrationConnectionGeneration",
                 Value(current.connection));
  if (error.empty())
    write.eraseField(thread, "hydrationError");
  else
    write.setField(thread, "hydrationError", Value(std::move(error)));
}

std::vector<NodeRef> WorkerLogic::activeAgentChildren(const NodeRef &thread) {
  std::vector<NodeRef> result;
  auto write = graph_.write();
  if (!thread || thread->id().kind != NodeKind::Thread ||
      write.find(thread->id()) != thread) {
    static_cast<void>(write.finish());
    return result;
  }

  std::unordered_set<const Node *> seen;
  for (const NodeRef &turn : write.children(thread)) {
    if (!turn || turn->id().kind != NodeKind::Turn)
      continue;
    for (const NodeRef &item : write.children(turn)) {
      if (!item || item->id().kind != NodeKind::Item)
        continue;
      const std::shared_ptr<const NodeState> state = write.state(item);
      const bool active = state->status == NodeStatus::Pending ||
                          state->status == NodeStatus::Running;
      if (!active)
        continue;
      for (const NodeRef &child :
           write.related(item, RelationKind::AgentChildThread)) {
        if (child && child->id().kind == NodeKind::Thread &&
            write.find(child->id()) == child && seen.insert(child.get()).second)
          result.emplace_back(child);
      }
    }
  }
  static_cast<void>(write.finish());
  return result;
}

ChannelSendStatus WorkerLogic::showNotice(std::string message) {
  if (message.empty())
    return ChannelSendStatus::Accepted;
  const std::uint64_t serial = nextNoticeSerial_++;
  GraphChange change;
  {
    auto write = graph_.write();
    NodeRef notice = write.upsert({NodeKind::Notice, "local-worker-notice"});
    write.setField(notice, "local", Value(true));
    write.setField(notice, "message", Value(std::move(message)));
    write.setField(notice, "noticeSerial", Value(serial));
    change = write.finish();
  }
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::selectThread(const NodeRef& thread) {
    GraphChange change;
    {
        auto write = graph_.write();
        selectThread(write, thread);
        change = write.finish();
    }
    return publish(std::move(change));
}

void WorkerLogic::selectThread(NodeGraph::WriteAccess& write, const NodeRef& thread) {
    if (thread && thread->id().kind == NodeKind::Thread && write.find(thread->id()) == thread) {
        NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
        const std::array<NodeRef, 1> target{thread};
        write.replaceRelated(runtime, RelationKind::UiSelectionTarget, target);
        write.setField(runtime, "uiSelectionSerial", Value(nextSelectionSerial_++));
    }
}

ChannelSendStatus WorkerLogic::inspectThread(const NodeRef& completedTurn) {
    GraphChange change;
    {
        auto write = graph_.write();
        if (completedTurn && completedTurn->id().kind == NodeKind::Turn && write.find(completedTurn->id()) == completedTurn) {
            const auto thread = write.parent(completedTurn);
            if (thread && exactStringFromValue(valueMember(*write.state(thread), "uninspectedResult")) == completedTurn->id().canonical) {
                write.eraseField(thread, "uninspectedResult");
            }
        }
        change = write.finish();
    }
    return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::resolveInteraction(const NodeRef &interaction) {
  return publish(updater_.resolveInteraction(interaction));
}

ChannelSendStatus
WorkerLogic::recordInteractionResponse(const NodeRef& interaction, std::string error, std::optional<Value::Object> authoredResponse) {
    return publish(updater_.recordInteractionResponse(interaction, std::move(error), std::move(authoredResponse)));
}

PromptTransition
WorkerLogic::admitPrompt(NodeAction action,
                         std::optional<std::int64_t> activityAt,
                         std::optional<std::int64_t> admittedAtMs) {
  if (action.kind != NodeActionKind::SubmitPrompt || !action.target) {
    return {showNotice("The prompt has no current destination thread"),
            std::nullopt};
  }
  PendingPrompt pending;
  pending.localPrompt = {};
  pending.thread = std::move(action.target);
  pending.promptText = std::move(action.promptText);
  pending.attachments = std::move(action.attachments);
  pending.options = std::move(action.payload);
  pending.creationCorrelation = std::move(action.correlation);
  return admit(std::move(pending), activityAt, admittedAtMs);
}

PromptTransition
WorkerLogic::admitFirstPrompt(RuntimeAction action,
                              std::optional<std::int64_t> activityAt,
                              std::optional<std::int64_t> admittedAtMs) {
  if (action.kind != RuntimeActionKind::CreateThread) {
    return {showNotice("The new-thread prompt could not be admitted"),
            std::nullopt};
  }
  PendingPrompt pending;
  pending.createsThread = true;
  pending.creationCorrelation = std::move(action.correlation);
  pending.promptText = std::move(action.promptText);
  pending.attachments = std::move(action.attachments);
  std::optional<Value::Object> options =
      takeObject(action.payload, "threadStart");
  if (std::optional<Value::Object> turnOptions =
          takeObject(action.payload, "turnStart"))
    pending.turnOptions = std::move(*turnOptions);
  pending.requestedName = takeString(action.payload, "requestedName");
  pending.sectionId = takeString(action.payload, "sectionId");
  pending.options = options ? std::move(*options) : std::move(action.payload);
  return admit(std::move(pending), activityAt, admittedAtMs);
}

PromptTransition WorkerLogic::admit(PendingPrompt pending,
                                    std::optional<std::int64_t> activityAt,
                                    std::optional<std::int64_t> admittedAtMs) {
  if (pending.promptText.empty() && pending.attachments.empty()) {
    return {showNotice("Enter a message or attach a file before sending"),
            std::nullopt};
  }

  const std::uint64_t submission = nextSubmissionId_++;
  const std::string suffix = std::to_string(submission);
  pending.clientUserMessageId = "codexui-" + suffix;
  if (pending.createsThread && pending.creationCorrelation.empty())
    pending.creationCorrelation = "worker-draft:" + suffix;

  GraphChange change;
  NodeRef selectedDraft;
  std::optional<PromptCommand> command;
  bool invalidTarget = false;
  std::string invalidTargetReason;
  {
    auto write = graph_.write();
    if (pending.createsThread) {
      if (const auto creating =
              creatingThreads_.find(pending.creationCorrelation);
          creating != creatingThreads_.end() && creating->second &&
          write.find(creating->second->id()) == creating->second) {
        pending.thread = creating->second;
        pending.createsThread = false;
        pending.options = std::move(pending.turnOptions);
      }
    }
    if (pending.createsThread) {
      NodeState threadState;
      threadState.status = NodeStatus::Pending;
      threadState.fields = {
          {"type", Value("localThread")},
          {"local", Value(true)},
          {"creationCorrelation", Value(pending.creationCorrelation)}};
      if (const auto cwd = pending.options.find("cwd");
          cwd != pending.options.end())
        threadState.fields.emplace("cwd", cwd->second);
      if (!pending.requestedName.empty())
        threadState.fields.emplace("name", Value(pending.requestedName));
      pending.thread = write.upsert(
          {NodeKind::Thread, "local-thread:" + suffix}, std::move(threadState));
      if (const NodeRef project = write.find(
              {NodeKind::Project, objectString(pending.options, "projectId")}))
        write.relate(pending.thread, RelationKind::ProjectMembership, project);
      if (const NodeRef section =
              write.find({NodeKind::ThreadSection, pending.sectionId}))
        write.relate(pending.thread, RelationKind::SectionMembership, section);
      creatingThreads_.insert_or_assign(pending.creationCorrelation,
                                        pending.thread);
      NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
      std::vector<NodeRef> roots =
          write.related(runtime, RelationKind::RootThread);
      roots.erase(std::remove(roots.begin(), roots.end(), pending.thread),
                  roots.end());
      roots.insert(roots.begin(), pending.thread);
      write.replaceRelated(runtime, RelationKind::RootThread, roots);
      selectedDraft = pending.thread;
    } else {
      const NodeRef current = write.find(pending.thread->id());
      if (current != pending.thread ||
          pending.thread->id().kind != NodeKind::Thread) {
        invalidTarget = true;
        invalidTargetReason = "The destination thread is no longer available";
      } else {
        const Value *recoveryOnly =
            valueMember(*write.state(current), "recoveryOnly");
        if (recoveryOnly && recoveryOnly->asBool() && *recoveryOnly->asBool()) {
          invalidTarget = true;
          invalidTargetReason =
              "Restore this unsent prompt before sending it again";
        }
        const std::string hydration =
            stringField(*write.state(current), "hydrationState");
        if (!invalidTarget &&
            (hydration == "loading" || hydration == "failed" ||
             (write.state(current)->status == NodeStatus::NotLoaded &&
              hydration != "ready"))) {
          invalidTarget = true;
          invalidTargetReason =
              hydration == "failed"
                  ? "Reload this thread before sending the preserved prompt"
                  : "Wait for this thread to finish loading before sending";
        }
      }
    }

    if (!invalidTarget && pending.thread) {
        for (const NodeRef& operation : write.related(pending.thread, RelationKind::PendingOperation)) {
            if (exactStringFromValue(valueMember(*write.state(operation), "method")) == "thread/revert") {
                invalidTarget = true;
                invalidTargetReason = "History removal is pending; wait before sending.";
            }
        }
    }

    if (invalidTarget) {
      // Queue admission already moved the user's draft off Qt-main. Preserve
      // it as an explicit failed local prompt if its target disappeared or
      // became recovery-only before the worker consumed the command.
      NodeState threadState;
      threadState.status = NodeStatus::Failed;
      threadState.fields = {{"type", Value("localRecoveryThread")},
                            {"local", Value(true)},
                            {"recoveryOnly", Value(true)},
                            {"name", Value("Unsent prompt")}};
      pending.thread =
          write.upsert({NodeKind::Thread, "local-recovery-thread:" + suffix},
                       std::move(threadState));
      NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
      std::vector<NodeRef> roots =
          write.related(runtime, RelationKind::RootThread);
      roots.insert(roots.begin(), pending.thread);
      write.replaceRelated(runtime, RelationKind::RootThread, roots);
      selectedDraft = pending.thread;
    }

    if (pending.thread) {
      NodeRef turn = activeTurn(write, pending.thread);
      const bool startsTurn = !turn;
      if (!turn) {
        NodeState turnState;
        turnState.status =
            invalidTarget ? NodeStatus::Failed : NodeStatus::Pending;
        turnState.fields = {
            {"type", Value(invalidTarget ? "localRecoveryTurn" : "localTurn")},
            {"local", Value(true)}};
        turn = write.upsert(
            {NodeKind::Turn,
             (invalidTarget ? "local-recovery-turn:" : "local-turn:") + suffix},
            std::move(turnState));
        write.setParent(pending.thread, turn);
      }

      NodeState promptState;
      promptState.status =
          invalidTarget ? NodeStatus::Failed : NodeStatus::Pending;
      promptState.fields = {
          {"type", Value("localPrompt")},
          {"local", Value(true)},
          {"submissionId", Value(submission)},
          {"clientUserMessageId", Value(pending.clientUserMessageId)},
          {"authoredText", Value(pending.promptText)},
          {"text", Value(composePromptMarkdown(pending.promptText,
                                               pending.attachments))},
          {"attachments", attachmentSummaries(pending.attachments)},
          {"dispatchState", Value(invalidTarget ? "failed" : "queued")},
          {"startsTurn", Value(startsTurn)},
          {"createsThread", Value(pending.createsThread)},
          {"threadId", Value(pending.thread->id().canonical)}};
      if (!pending.creationCorrelation.empty())
        promptState.fields.emplace("creationCorrelation",
                                   Value(pending.creationCorrelation));
      if (pending.createsThread) {
        promptState.fields.emplace("threadStartOptions",
                                   Value(pending.options));
        promptState.fields.emplace("turnStartOptions",
                                   Value(pending.turnOptions));
        if (!pending.requestedName.empty())
          promptState.fields.emplace("requestedName",
                                     Value(pending.requestedName));
        if (!pending.sectionId.empty())
          promptState.fields.emplace("sectionId", Value(pending.sectionId));
      }
      if (invalidTarget) {
        promptState.fields.emplace("error", Value(invalidTargetReason));
        promptState.fields.emplace("requiresExplicitRecovery", Value(true));
      }
      if (admittedAtMs)
        promptState.fields.emplace("admittedAtMs", Value(*admittedAtMs));
      if (!startsTurn)
        promptState.fields.emplace(
            "expectedTurnId",
            Value(protocolCanonicalId(*write.state(turn), turn)));
      pending.localPrompt = write.upsert(
          {NodeKind::Item, "local-prompt:" + suffix}, std::move(promptState));
      write.setParent(turn, pending.localPrompt);
      if (startsTurn) {
        const std::array<NodeRef, 1> root{pending.localPrompt};
        write.replaceRelated(turn, RelationKind::TurnRootItem, root);
      }
      NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
      write.relate(runtime, RelationKind::PendingPrompt, pending.localPrompt);
      write.relate(pending.thread, RelationKind::PendingPrompt,
                   pending.localPrompt);
      if (activityAt && startsTurn) {
        const std::int64_t promptActivityAt =
            advancePromptActivity(write, pending.thread, *activityAt);
        write.setField(pending.localPrompt, "sortActivityAt",
                       Value(promptActivityAt));
      }
      if (!invalidTarget) {
        const NodeRef ownerThread = pending.thread;
        promptQueues_[pending.thread.get()].emplace_back(std::move(pending));
        command = takeNextPrompt(write, ownerThread);
      }
    }
    selectThread(write, selectedDraft);
    if (invalidTarget) {
      NodeRef notice =
          write.upsert({NodeKind::Notice, "local-worker-notice"});
      write.setField(notice, "local", Value(true));
      write.setField(notice, "message", Value(invalidTargetReason));
      write.setField(notice, "noticeSerial", Value(nextNoticeSerial_++));
    }
    change = write.finish();
  }
  return {publish(std::move(change)), std::move(command)};
}

std::int64_t
WorkerLogic::advancePromptActivity(NodeGraph::WriteAccess &write,
                                   const NodeRef &target,
                                   std::int64_t proposedActivityAt) {
  std::int64_t activityAt = proposedActivityAt;
  const auto retainMaximum = [&activityAt](const Value *value) {
    if (!value)
      return;
    if (const std::int64_t *number = value->asInt64()) {
      if (*number >= activityAt && *number < INT64_MAX)
        activityAt = *number + 1;
    } else if (const std::uint64_t *number = value->asUInt64()) {
      if (*number >= static_cast<std::uint64_t>(
                         std::max<std::int64_t>(0, activityAt)) &&
          *number < static_cast<std::uint64_t>(INT64_MAX))
        activityAt = static_cast<std::int64_t>(*number) + 1;
    }
  };
  for (const NodeRef &node : write.orderedNodes()) {
    if (!node || node->id().kind != NodeKind::Thread)
      continue;
    const std::shared_ptr<const NodeState> state = write.state(node);
    for (const std::string_view key :
         {std::string_view("updatedAt"), std::string_view("recencyAt"),
          std::string_view("localPromptActivityAt")}) {
      retainMaximum(valueMember(*state, key));
    }
  }

  NodeRef thread = target;
  std::unordered_set<const Node *> visited;
  while (thread && visited.insert(thread.get()).second) {
    write.setField(thread, "localPromptActivityAt", Value(activityAt));
    write.setField(thread, "localActivityAt", Value(activityAt));

    const std::vector<NodeRef> owners =
        write.related(thread, RelationKind::ThreadOwner);
    thread = owners.empty() ? NodeRef{} : owners.front();
  }
  return activityAt;
}

void WorkerLogic::recomputePromptActivity(NodeGraph::WriteAccess &write) {
  std::unordered_map<const Node *, std::int64_t> activityByThread;
  std::unordered_map<const Node *, NodeRef> threads;
  for (const NodeRef &thread : write.orderedNodes()) {
    if (!thread || thread->id().kind != NodeKind::Thread)
      continue;
    threads.emplace(thread.get(), thread);
    const auto state = write.state(thread);
    if (const auto confirmed =
            integerField(*state, "confirmedLocalPromptActivityAt"))
      activityByThread.insert_or_assign(thread.get(), *confirmed);
    for (const NodeRef &prompt :
         write.related(thread, RelationKind::PendingPrompt)) {
      if (!prompt || prompt->id().kind != NodeKind::Item)
        continue;
      const auto promptState = write.state(prompt);
      if (stringField(*promptState, "type") != "localPrompt")
        continue;
      const Value *startsTurn = valueMember(*promptState, "startsTurn");
      const bool *beginsTurn = startsTurn ? startsTurn->asBool() : nullptr;
      if (!beginsTurn || !*beginsTurn)
        continue;
      const std::string dispatch = stringField(*promptState, "dispatchState");
      if (dispatch == "failed" || dispatch == "uncertain")
        continue;
      const auto activity = integerField(*promptState, "sortActivityAt");
      if (!activity)
        continue;
      auto [found, inserted] =
          activityByThread.emplace(thread.get(), *activity);
      if (!inserted && *activity > found->second)
        found->second = *activity;
    }
  }

  for (const auto &[rawThread, activity] :
       std::vector<std::pair<const Node *, std::int64_t>>(
           activityByThread.begin(), activityByThread.end())) {
    NodeRef thread = threads.at(rawThread);
    std::unordered_set<const Node *> visited;
    while (thread && visited.insert(thread.get()).second) {
      auto [found, inserted] = activityByThread.emplace(thread.get(), activity);
      if (!inserted && activity > found->second)
        found->second = activity;
      const std::vector<NodeRef> owners =
          write.related(thread, RelationKind::ThreadOwner);
      thread = owners.empty() ? NodeRef{} : owners.front();
    }
  }

  for (const auto &[rawThread, thread] : threads) {
    const auto activity = activityByThread.find(rawThread);
    if (activity == activityByThread.end())
      write.eraseField(thread, "localPromptActivityAt");
    else
      write.setField(thread, "localPromptActivityAt", Value(activity->second));
  }
}

NodeRef WorkerLogic::activeTurn(NodeGraph::WriteAccess &write,
                                const NodeRef &thread) const {
  const std::vector<NodeRef> indexed =
      write.related(thread, RelationKind::ActiveTurn);
  if (!indexed.empty() && indexed.front() &&
      indexed.front()->id().kind == NodeKind::Turn)
    return indexed.front();
  return {};
}

std::optional<PromptCommand>
WorkerLogic::takeNextPrompt(NodeGraph::WriteAccess &write,
                            const NodeRef &thread) {
  if (!thread || promptInFlight_.contains(thread.get()))
    return std::nullopt;
  auto queue = promptQueues_.find(thread.get());
  while (queue != promptQueues_.end() && !queue->second.empty()) {
    PendingPrompt pending = std::move(queue->second.front());
    queue->second.pop_front();
    if (write.find(pending.localPrompt->id()) != pending.localPrompt)
      continue;

    PromptCommand command;
    command.kind = pending.createsThread ? PromptCommandKind::CreateThread
                                         : PromptCommandKind::StartTurn;
    command.localPrompt = pending.localPrompt;
    command.thread = thread;
    command.clientUserMessageId = std::move(pending.clientUserMessageId);
    command.promptText = std::move(pending.promptText);
    command.attachments = std::move(pending.attachments);
    command.turnOptions = std::move(pending.turnOptions);
    command.requestedName = std::move(pending.requestedName);
    command.sectionId = std::move(pending.sectionId);
    command.creationCorrelation = std::move(pending.creationCorrelation);

    if (!pending.createsThread) {
      if (NodeRef running = activeTurn(write, thread)) {
        command.kind = PromptCommandKind::SteerTurn;
        command.expectedTurnId =
            protocolCanonicalId(*write.state(running), running);
        NodeRef oldParent = write.parent(command.localPrompt);
        write.setParent(running, command.localPrompt);
        if (oldParent && oldParent != running && isLocalShell(oldParent) &&
            write.children(oldParent).empty())
          write.remove(oldParent);
        write.setField(command.localPrompt, "startsTurn", Value(false));
        write.setField(command.localPrompt, "expectedTurnId",
                       Value(command.expectedTurnId));
        write.eraseField(command.localPrompt, "sortActivityAt");
      } else {
        write.setField(command.localPrompt, "startsTurn", Value(true));
        write.eraseField(command.localPrompt, "expectedTurnId");
        const auto promptState = write.state(command.localPrompt);
        if (!integerField(*promptState, "sortActivityAt")) {
          if (const auto admittedAtMs =
                  integerField(*promptState, "admittedAtMs")) {
            const std::int64_t activityAt =
                advancePromptActivity(write, thread, *admittedAtMs / 1000);
            write.setField(command.localPrompt, "sortActivityAt",
                           Value(activityAt));
          }
        }
      }
    }
    if (command.kind != PromptCommandKind::SteerTurn)
      command.options = std::move(pending.options);
    write.setField(command.localPrompt, "dispatchState", Value("dispatching"));
    promptInFlight_.insert_or_assign(thread.get(), command.localPrompt);
    if (queue->second.empty())
      promptQueues_.erase(queue);
    return command;
  }
  if (queue != promptQueues_.end())
    promptQueues_.erase(queue);
  return std::nullopt;
}

ChannelSendStatus
WorkerLogic::completeCreatedThread(DecodedMessage result, PromptCommand& command, std::string threadId, NodeState providerState) {
    GraphChange change;
    {
        auto write = graph_.write();
        static_cast<void>(updater_.applyInto(write, result));
        if (command.kind == PromptCommandKind::CreateThread && !threadId.empty() && command.thread && command.localPrompt &&
            write.find(command.thread->id()) == command.thread && write.find(command.localPrompt->id()) == command.localPrompt) {
            const NodeRef draft = command.thread;
            const auto draftState = write.state(draft);
            NodeRef authoritative = write.find({NodeKind::Thread, threadId});
            if (!authoritative) {
                authoritative = write.upsert({NodeKind::Thread, std::move(threadId)}, std::move(providerState));
            }
            // thread/start supplies the complete initial authority, including display readiness.
            updateThreadHydration(write, authoritative, "ready", {});
            const auto* developer = valueMember(command.options, "developerInstructions");
            if (developer && developer->asString() && !developer->asString()->empty() &&
                !boolFromValue(valueMember(command.options, "ephemeral"))) {
                write.setField(authoritative, "instructionHistory", Value(Value::Object{{"initial", *developer}}));
            }

            for (const std::string_view key : {std::string_view("localActivityAt"),
                                               std::string_view("localPromptActivityAt"),
                                               std::string_view("confirmedLocalPromptActivityAt"),
                                               std::string_view("creationCorrelation"),
                                               std::string_view("cwd")}) {
                if (const Value* value = valueMember(*draftState, key)) {
                    write.setField(authoritative, std::string(key), *value);
                }
            }
            if (const std::string chosenName = stringField(*draftState, "name"); !chosenName.empty()) {
                write.setField(authoritative, "localNameOverlay", Value(chosenName));
                write.setField(authoritative, "name", Value(chosenName));
            }
            const auto draftChildren = write.children(draft);
            for (const NodeRef& child : draftChildren) {
                write.setParent(authoritative, child);
            }
            const auto prompts = write.related(draft, RelationKind::PendingPrompt);
            for (const NodeRef& prompt : prompts) {
                write.relate(authoritative, RelationKind::PendingPrompt, prompt);
                write.setField(prompt, "threadId", Value(authoritative->id().canonical));
            }
            if (const NodeRef runtime = write.find({NodeKind::Runtime, "runtime"})) {
                auto roots = write.related(runtime, RelationKind::RootThread);
                roots.erase(std::remove(roots.begin(), roots.end(), draft), roots.end());
                roots.erase(std::remove(roots.begin(), roots.end(), authoritative), roots.end());
                roots.insert(roots.begin(), authoritative);
                write.replaceRelated(runtime, RelationKind::RootThread, roots);
            }
            if (auto queued = promptQueues_.find(draft.get()); queued != promptQueues_.end()) {
                auto moved = std::move(queued->second);
                promptQueues_.erase(queued);
                auto& destination = promptQueues_[authoritative.get()];
                for (PendingPrompt& entry : moved) {
                    entry.thread = authoritative;
                    destination.emplace_back(std::move(entry));
                }
            }
            if (auto inFlight = promptInFlight_.find(draft.get()); inFlight != promptInFlight_.end()) {
                NodeRef prompt = std::move(inFlight->second);
                promptInFlight_.erase(inFlight);
                promptInFlight_.insert_or_assign(authoritative.get(), std::move(prompt));
            }
            if (!command.creationCorrelation.empty()) {
                const auto creating = creatingThreads_.find(command.creationCorrelation);
                if (creating != creatingThreads_.end() && creating->second == draft) {
                    creatingThreads_.erase(creating);
                }
            }
            // Selection and retirement are one graph transition, including coalesced delivery.
            selectThread(write, authoritative);
            write.remove(draft);
            command.thread = authoritative;
            command.kind = PromptCommandKind::StartTurn;
            command.expectedTurnId.clear();
            command.options = std::move(command.turnOptions);
        }
        change = write.finish();
    }
    forgetRemoved(change);
    return publish(std::move(change));
}

ChannelSendStatus
WorkerLogic::markPromptDispatched(const NodeRef &localPrompt,
                                  const ProtocolRequestId &requestId) {
  GraphChange change;
  {
    auto write = graph_.write();
    if (!localPrompt || write.find(localPrompt->id()) != localPrompt)
      return ChannelSendStatus::Accepted;
    write.setField(localPrompt, "dispatchState", Value("inFlight"));
    write.setField(localPrompt, "requestId", Value(requestId.canonical()));
    write.setStatus(localPrompt, NodeStatus::Running);
    change = write.finish();
  }
  return publish(std::move(change));
}

PromptTransition
WorkerLogic::completePrompt(const NodeRef &localPrompt, bool accepted,
                            std::string error,
                            std::optional<std::string> turnId) {
  GraphChange change;
  std::optional<PromptCommand> next;
  {
    auto write = graph_.write();
    next = completePrompt(write, localPrompt, accepted, std::move(error),
                          std::move(turnId));
    change = write.finish();
  }
  forgetRemoved(change);
  return {publish(std::move(change)), std::move(next)};
}

PromptTransition WorkerLogic::completePromptResult(
    DecodedMessage result, const NodeRef &localPrompt, bool accepted,
    std::string error, std::optional<std::string> turnId) {
  GraphChange change;
  std::optional<PromptCommand> next;
  {
    auto write = graph_.write();
    bool requiresRecovery = false;
    if (localPrompt && write.find(localPrompt->id()) == localPrompt) {
      const std::shared_ptr<const NodeState> state = write.state(localPrompt);
      const Value *value = valueMember(*state, "requiresExplicitRecovery");
      requiresRecovery = value && value->asBool() && *value->asBool();
    }
    if (requiresRecovery) {
      // Deletion or a provider-generation reset has already made delivery
      // uncertain. Retire only the exact operation; a late result must not
      // recreate the removed destination or silently acknowledge the prompt.
      if (result.expectedNode &&
          write.find(result.expectedNode->id()) == result.expectedNode)
        write.remove(result.expectedNode);
      forgetPrompt(localPrompt);
    } else {
      static_cast<void>(updater_.applyInto(write, result));
      next = completePrompt(write, localPrompt, accepted, std::move(error),
                            std::move(turnId));
    }
    change = write.finish();
  }
  forgetRemoved(change);
  return {publish(std::move(change)), std::move(next)};
}

std::optional<PromptCommand> WorkerLogic::completePrompt(
    NodeGraph::WriteAccess &write, const NodeRef &localPrompt, bool accepted,
    std::string error, std::optional<std::string> turnId) {
  if (!localPrompt || write.find(localPrompt->id()) != localPrompt)
    return std::nullopt;
  const std::shared_ptr<const NodeState> initialState =
      write.state(localPrompt);
  const Value *recovery =
      valueMember(*initialState, "requiresExplicitRecovery");
  if (recovery && recovery->asBool() && *recovery->asBool()) {
    forgetPrompt(localPrompt);
    return std::nullopt;
  }
  NodeRef thread = containingThread(write, localPrompt);
  if (!thread)
    return std::nullopt;
  if (auto inFlight = promptInFlight_.find(thread.get());
      inFlight != promptInFlight_.end() && inFlight->second == localPrompt)
    promptInFlight_.erase(inFlight);

  const std::shared_ptr<const NodeState> promptState = write.state(localPrompt);
  const Value *materialized = valueMember(*promptState, "uiMaterialized");
  const bool uiMaterialized =
      materialized && materialized->asBool() && *materialized->asBool();
  const Value *startsTurnValue = valueMember(*promptState, "startsTurn");
  const bool startsTurn = startsTurnValue && startsTurnValue->asBool() &&
                          *startsTurnValue->asBool();

  if (accepted && startsTurn) {
    if (const auto activity = integerField(*promptState, "sortActivityAt")) {
      NodeRef owner = thread;
      std::unordered_set<const Node *> visited;
      while (owner && visited.insert(owner.get()).second) {
        const auto state = write.state(owner);
        const auto previous =
            integerField(*state, "confirmedLocalPromptActivityAt");
        if (!previous || *activity > *previous)
          write.setField(owner, "confirmedLocalPromptActivityAt",
                         Value(*activity));
        const std::vector<NodeRef> owners =
            write.related(owner, RelationKind::ThreadOwner);
        owner = owners.empty() ? NodeRef{} : owners.front();
      }
    }
  }

  if (uiMaterialized) {
    NodeRef provisionalTurn = write.parent(localPrompt);
    write.remove(localPrompt);
    if (provisionalTurn && isLocalShell(provisionalTurn) &&
        write.children(provisionalTurn).empty())
      write.remove(provisionalTurn);
    if (thread && isLocalShell(thread) && write.children(thread).empty())
      write.remove(thread);
  } else if (accepted) {
    write.setField(localPrompt, "dispatchState",
                   Value("awaitingMaterialization"));
    // Request acceptance is not yet visible completion. The retained Qt card
    // keeps its original admission deadline and decides locally when delayed
    // feedback begins; worker traffic must not force or restart animation.
    write.eraseField(localPrompt, "error");
    write.eraseField(localPrompt, "requiresExplicitRecovery");
    write.setStatus(localPrompt, NodeStatus::Running);
    if (turnId && !turnId->empty()) {
      NodeRef turn =
          write.upsert(scopedTurnNodeId(thread->id().canonical, *turnId));
      write.setField(turn, "protocolId", Value(*turnId));
      write.setField(turn, "protocolThreadId", Value(thread->id().canonical));
      if (!write.parent(turn))
        write.setParent(thread, turn);
      const NodeStatus turnStatus = write.state(turn)->status;
      if (turnStatus == NodeStatus::Unknown ||
          turnStatus == NodeStatus::Pending ||
          turnStatus == NodeStatus::NotLoaded)
        write.setStatus(turn, NodeStatus::Running);
      const NodeStatus currentTurnStatus = write.state(turn)->status;
      if (currentTurnStatus == NodeStatus::Running) {
        const std::array<NodeRef, 1> activeTurn{turn};
        write.replaceRelated(thread, RelationKind::ActiveTurn, activeTurn);
      } else
        write.unrelate(thread, RelationKind::ActiveTurn, turn);
      NodeRef previous = write.parent(localPrompt);
      write.setParent(turn, localPrompt);
      if (startsTurn) {
        const std::vector<NodeRef> roots =
            write.related(turn, RelationKind::TurnRootItem);
        if (roots.empty() ||
            std::ranges::find(roots, localPrompt) != roots.end()) {
          std::vector<NodeRef> ordered = write.children(turn);
          ordered.erase(std::remove(ordered.begin(), ordered.end(), localPrompt),
                        ordered.end());
          ordered.insert(ordered.begin(), localPrompt);
          write.replaceChildren(turn, ordered);
          const std::array<NodeRef, 1> root{localPrompt};
          write.replaceRelated(turn, RelationKind::TurnRootItem, root);
        }
      }
      if (previous && previous != turn)
        write.unrelate(previous, RelationKind::TurnRootItem, localPrompt);
      if (previous && previous != turn && isLocalShell(previous) &&
          write.children(previous).empty())
        write.remove(previous);
      write.setField(localPrompt, "turnId", Value(*turnId));
    }
  } else {
    const std::string failure =
        error.empty() ? "Prompt submission failed" : std::move(error);
    write.setField(localPrompt, "dispatchState", Value("failed"));
    write.setField(localPrompt, "error", Value(failure));
    write.setField(localPrompt, "requiresExplicitRecovery", Value(true));
    write.setStatus(localPrompt, NodeStatus::Failed);

    // A failed thread/start has no canonical destination for later prompts.
    // Keep every authored draft visible as failed; never turn a queued draft
    // into an automatic request against the local-only thread id.
    if (thread->id().canonical.starts_with("local-thread:")) {
      write.setStatus(thread, NodeStatus::Failed);
      const std::string correlation =
          stringField(*write.state(localPrompt), "creationCorrelation");
      if (!correlation.empty()) {
        const auto creating = creatingThreads_.find(correlation);
        if (creating != creatingThreads_.end() && creating->second == thread)
          creatingThreads_.erase(creating);
      }
      if (auto queued = promptQueues_.find(thread.get());
          queued != promptQueues_.end()) {
        for (const PendingPrompt &pending : queued->second) {
          if (!pending.localPrompt ||
              write.find(pending.localPrompt->id()) != pending.localPrompt)
            continue;
          write.setField(pending.localPrompt, "dispatchState", Value("failed"));
          write.setField(pending.localPrompt, "error", Value(failure));
          write.setField(pending.localPrompt, "requiresExplicitRecovery",
                         Value(true));
          write.setStatus(pending.localPrompt, NodeStatus::Failed);
        }
        promptQueues_.erase(queued);
      }
    }
  }
  std::optional<PromptCommand> next;
  if (accepted || !thread->id().canonical.starts_with("local-thread:"))
    next = takeNextPrompt(write, thread);
  recomputePromptActivity(write);
  return next;
}

PromptTransition WorkerLogic::failPrompt(const NodeRef &localPrompt,
                                         std::string error) {
  return completePrompt(localPrompt, false, std::move(error));
}

ChannelSendStatus WorkerLogic::promptMaterialized(const NodeRef &localPrompt) {
  GraphChange change;
  bool retainedForResult = false;
  {
    auto write = graph_.write();
    if (!localPrompt || write.find(localPrompt->id()) != localPrompt)
      return ChannelSendStatus::Accepted;
    NodeRef turn = write.parent(localPrompt);
    NodeRef thread = turn ? write.parent(turn) : NodeRef{};
    const auto inFlight =
        thread ? promptInFlight_.find(thread.get()) : promptInFlight_.end();
    retainedForResult =
        inFlight != promptInFlight_.end() && inFlight->second == localPrompt;
    if (retainedForResult) {
      // The authoritative user item can arrive before the turn request's
      // JSON-RPC result. The widget has moved to that item, but this small
      // current node must keep the per-thread dispatch slot until the exact
      // result advances the queue.
      write.setField(localPrompt, "uiMaterialized", Value(true));
    } else {
      write.remove(localPrompt);
      if (turn && isLocalShell(turn) && write.children(turn).empty())
        write.remove(turn);
      if (thread && isLocalShell(thread) && write.children(thread).empty())
        write.remove(thread);
    }
    change = write.finish();
  }
  if (!retainedForResult)
    forgetPrompt(localPrompt);
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::acknowledgeUiDetached(NodeRef node) {
  GraphChange change;
  {
    const std::array<NodeRef, 1> detached{std::move(node)};
    auto write = graph_.write();
    write.releaseRetired(detached);
    change = write.finish();
  }
  return publish(std::move(change));
}

ChannelSendStatus WorkerLogic::sendWorkerStopped(std::string reason) {
  WorkerStopped stopped{std::move(reason)};
  return channels_.sendEvent(stopped);
}

ChannelSendStatus WorkerLogic::publish(GraphChange change) {
  return channels_.sendGraphChanged(std::move(change));
}

std::uint64_t WorkerLogic::resetProviderDerived(NodeGraph::WriteAccess &write,
                                                std::string_view reason) {
  const std::vector<NodeRef> nodes = write.orderedNodes();
  std::unordered_set<const Node *> retained;
  std::vector<NodeRef> prompts;
  std::vector<NodeRef> interactions;
  if (NodeRef runtime = write.find({NodeKind::Runtime, "runtime"}))
    retained.insert(runtime.get());
  std::uint64_t authorityRevision = 0;
  if (NodeRef connection = write.find({NodeKind::Connection, "connection"})) {
    retained.insert(connection.get());
    authorityRevision = write.revision() + 1;
    write.setField(connection, "providerAuthorityRevision",
                   Value(authorityRevision));
  }

  for (const NodeRef &node : nodes) {
    if (node && node->id().kind == NodeKind::Interaction) {
      interactions.emplace_back(node);
      retained.insert(node.get());
      continue;
    }
    if (!node || node->id().kind != NodeKind::Item ||
        !isLocalPrompt(*write.state(node)))
      continue;
    prompts.emplace_back(node);
    retained.insert(node.get());
  }

  NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
  retained.insert(runtime.get());
  write.setField(runtime, "initialized", Value(false));
  for (const NodeRef &interaction : interactions) {
      const bool submitted = interactionSubmitted(*write.state(interaction));
      write.setStatus(interaction, NodeStatus::Failed);
      write.setField(interaction, "recoveryOnly", Value(true));
      write.setField(interaction,
                     "error",
                     Value(submitted        ? "Provider changed. Response delivery is unknown."
                           : reason.empty() ? "The provider reset before the response was sent"
                                            : std::string(reason)));
  }
  std::unordered_map<const Node *, NodeRef> recoveryByFormerThread;
  std::vector<NodeRef> recoveryThreads;
  for (const NodeRef &prompt : prompts) {
    NodeRef formerThread = containingThread(write, prompt);
    NodeRef recoveryThread;
    if (const auto found = recoveryByFormerThread.find(formerThread.get());
        found != recoveryByFormerThread.end()) {
      recoveryThread = found->second;
    } else {
      const std::string recoveryId = std::to_string(nextSubmissionId_++);
      NodeState threadState;
      threadState.status = NodeStatus::Failed;
      threadState.fields = {{"type", Value("localRecoveryThread")},
                            {"local", Value(true)},
                            {"recoveryOnly", Value(true)},
                            {"name", Value("Unsent prompt")}};
      recoveryThread = write.upsert(
          {NodeKind::Thread, "local-recovery-thread:" + recoveryId},
          std::move(threadState));
      recoveryByFormerThread.emplace(formerThread.get(), recoveryThread);
      recoveryThreads.emplace_back(recoveryThread);
    }
    const std::string turnId = std::to_string(nextSubmissionId_++);
    NodeState turnState;
    turnState.status = NodeStatus::Failed;
    turnState.fields = {{"type", Value("localRecoveryTurn")},
                        {"local", Value(true)}};
    NodeRef recoveryTurn =
        write.upsert({NodeKind::Turn, "local-recovery-turn:" + turnId},
                     std::move(turnState));
    write.setParent(recoveryThread, recoveryTurn);
    write.setParent(recoveryTurn, prompt);

    write.setStatus(prompt, NodeStatus::Failed);
    write.setField(prompt, "dispatchState", Value("uncertain"));
    write.setField(prompt, "error",
                   Value(reason.empty() ? "Provider state was reset"
                                        : std::string(reason)));
    write.setField(prompt, "requiresExplicitRecovery", Value(true));
    write.setField(prompt, "threadId", Value(recoveryThread->id().canonical));
    write.eraseField(prompt, "turnId");
    write.eraseField(prompt, "expectedTurnId");
    write.eraseField(prompt, "requestId");
    write.relate(runtime, RelationKind::PendingPrompt, prompt);
    write.relate(recoveryThread, RelationKind::PendingPrompt, prompt);
  }

  // Every provider-derived node, including the former canonical owners of a
  // recovery prompt, is retired. Reused provider ids therefore allocate fresh
  // NodeRefs and cannot inherit local recovery fields.
  std::vector<NodeRef> removed;
  removed.reserve(nodes.size());
  for (const NodeRef &node : nodes)
    if (!retained.contains(node.get()))
      removed.emplace_back(node);
  write.removeMany(removed);
  write.replaceRelated(runtime, RelationKind::RootThread, recoveryThreads);
  promptQueues_.clear();
  promptInFlight_.clear();
  creatingThreads_.clear();
  return authorityRevision;
}

void WorkerLogic::forgetPrompt(const NodeRef &localPrompt) {
  if (!localPrompt)
    return;
  for (auto iterator = promptInFlight_.begin();
       iterator != promptInFlight_.end();) {
    if (iterator->second == localPrompt)
      iterator = promptInFlight_.erase(iterator);
    else
      ++iterator;
  }
  for (auto iterator = promptQueues_.begin();
       iterator != promptQueues_.end();) {
    std::erase_if(iterator->second, [&](const PendingPrompt &pending) {
      return pending.localPrompt == localPrompt;
    });
    if (iterator->second.empty())
      iterator = promptQueues_.erase(iterator);
    else
      ++iterator;
  }
}

} // namespace codexui::nodegraph
