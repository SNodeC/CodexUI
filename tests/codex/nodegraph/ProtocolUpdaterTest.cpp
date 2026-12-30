// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/nodegraph/ProtocolUpdater.h"

#include "../TimingPolicy.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ProtocolCatalog.h"
#include "codex/nodegraph/Value.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <ranges>
#include <ratio>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace codexui::nodegraph;

int failures = 0;

void require(bool condition, std::string_view message) {
  if (condition)
    return;
  ++failures;
  std::cerr << "FAILED: " << message << '\n';
}

DecodedMessageKind decodedKind(ProtocolDirection direction) {
  switch (direction) {
  case ProtocolDirection::ClientRequest:
    return DecodedMessageKind::ClientRequest;
  case ProtocolDirection::ServerRequest:
    return DecodedMessageKind::ServerRequest;
  case ProtocolDirection::ServerNotification:
    return DecodedMessageKind::ServerNotification;
  case ProtocolDirection::ClientNotification:
    return DecodedMessageKind::ClientNotification;
  }
  return DecodedMessageKind::ServerNotification;
}

const Value *field(const std::shared_ptr<const NodeState> &state,
                   std::string_view key) {
  if (!state)
    return nullptr;
  const auto found = state->fields.find(key);
  return found == state->fields.end() ? nullptr : &found->second;
}

const Value *objectField(const Value::Object *object, std::string_view key) {
  if (!object)
    return nullptr;
  const auto found = object->find(key);
  return found == object->end() ? nullptr : &found->second;
}

std::uint64_t unsignedField(const Value::Object *object, std::string_view key) {
  const Value *value = objectField(object, key);
  if (const std::uint64_t *number = value ? value->asUInt64() : nullptr)
    return *number;
  if (const std::int64_t *number = value ? value->asInt64() : nullptr;
      number && *number >= 0)
    return static_cast<std::uint64_t>(*number);
  return 0;
}

std::uint64_t
settingAcknowledgedAt(const std::shared_ptr<const NodeState> &state,
                      std::string_view setting) {
  const Value *value = field(state, "settingsAcknowledgements");
  return unsignedField(value ? value->asObject() : nullptr, setting);
}

std::vector<std::string> canonicalIds(const std::vector<NodeRef> &nodes) {
  std::vector<std::string> result;
  result.reserve(nodes.size());
  for (const NodeRef &node : nodes)
    result.emplace_back(node->id().canonical);
  return result;
}

std::vector<std::string> protocolIds(const NodeGraph::ReadAccess &read,
                                     const std::vector<NodeRef> &nodes) {
  std::vector<std::string> result;
  result.reserve(nodes.size());
  for (const NodeRef &node : nodes)
    result.emplace_back(protocolCanonicalId(*read.state(node), node));
  return result;
}

NodeRef candidateSource(const InspectorAgentSelector &selector,
                        std::size_t field) {
  if (field >= selector.candidates.size() ||
      selector.candidates[field].empty())
    return {};
  const std::size_t contributor = *selector.candidates[field].rbegin() / 2;
  return contributor < selector.contributors.size()
             ? selector.contributors[contributor]
             : NodeRef{};
}

NodeRef findTurn(const NodeGraph::ReadAccess &read, std::string_view threadId,
                 std::string_view turnId) {
  return read.find(scopedTurnNodeId(threadId, turnId));
}

NodeRef findItem(const NodeGraph::ReadAccess &read, std::string_view threadId,
                 std::string_view turnId, std::string_view itemId) {
  return read.find(
      scopedItemNodeId(scopedTurnNodeId(threadId, turnId), itemId));
}

NodeRef findProtocolNode(const NodeGraph::ReadAccess &read, NodeKind kind,
                         std::string_view protocolId,
                         std::uint64_t connectionGeneration) {
  for (const NodeRef &node : read.orderedNodes()) {
    if (node->id().kind != kind)
      continue;
    const auto state = read.state(node);
    const Value *generation = field(state, "connectionGeneration");
    if (protocolCanonicalId(*state, node) == protocolId && generation &&
        generation->asUInt64() &&
        *generation->asUInt64() == connectionGeneration)
      return node;
  }
  return {};
}

ApplyResult applyCorrelatedResult(ProtocolUpdater &updater,
                                  DecodedMessage result,
                                  Value::Object requestPayload = {}) {
  static std::uint64_t generatedRequestId = 0;
  if (!result.requestId)
    result.requestId = ProtocolRequestId("test-correlated-result:" +
                                         std::to_string(++generatedRequestId));
  const ApplyResult request =
      updater.apply({DecodedMessageKind::ClientRequest, result.method,
                     result.requestId, std::move(requestPayload)});
  require(request.primary && request.primary->id().kind == NodeKind::Operation,
          "a result fixture admits its operation before delivering the result");
  result.expectedNode = request.primary;
  return updater.apply(std::move(result));
}

void groupedListsPreserveInterveningAssignments() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const Value::Object oldThread{
      {"id", "group-thread"},
      {"name", "Grouped thread"},
      {"projectId", "project-one"},
      {"section", Value::Object{{"id", "section-one"}, {"name", "One"}}}};
  static_cast<void>(
      applyCorrelatedResult(updater, {DecodedMessageKind::ClientResult,
                                      "thread/list",
                                      {},
                                      {{"data", Value::Array{oldThread}}}}));
  const ProtocolRequestId pageId("older-group-page");
  const auto page = updater.apply({DecodedMessageKind::ClientRequest,
                                   "thread/list",
                                   pageId,
                                   {{"projectId", "project-one"}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "thread/project/updated",
       {},
       {{"threadId", "group-thread"}, {"projectId", "project-two"}}}));
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/section/move", {}, {}},
      {{"threadId", "group-thread"}, {"sectionId", "section-two"}}));
  static_cast<void>(updater.apply({DecodedMessageKind::ClientResult,
                                   "thread/list",
                                   pageId,
                                   {{"data", Value::Array{oldThread}}},
                                   page.primary}));
  {
    auto read = graph.tryRead();
    const auto thread = read->find({NodeKind::Thread, "group-thread"});
    const auto project = read->related(thread, RelationKind::ProjectMembership);
    const auto section = read->related(thread, RelationKind::SectionMembership);
    require(project.size() == 1 &&
                project.front()->id().canonical == "project-two" &&
                section.size() == 1 &&
                section.front()->id().canonical == "section-two",
            "a delayed filtered page cannot undo newer project or section "
            "assignments");
  }
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "project/changed",
       {},
       {{"projectId", "project-two"}, {"changeType", "deleted"}}}));
  {
    auto read = graph.tryRead();
    const auto thread = read->find({NodeKind::Thread, "group-thread"});
    require(thread && !read->find({NodeKind::Project, "project-two"}) &&
                read->related(thread, RelationKind::ProjectMembership).empty(),
            "a project deletion notification removes grouping, not its thread");
  }
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/section/move", {}, {}},
      {{"threadId", "group-thread"}, {"sectionId", nullptr}}));
  {
    auto read = graph.tryRead();
    const auto thread = read->find({NodeKind::Thread, "group-thread"});
    require(thread &&
                read->related(thread, RelationKind::SectionMembership).empty(),
            "an empty success result applies explicit-null section removal "
            "through request correlation");
  }
}

void catalogIsComplete() {
  const auto methods = protocolMethods();
  require(methods.size() == 271, "catalog has all 271 methods");
  require(protocolMethodCount(ProtocolDirection::ClientRequest) == 173,
          "catalog has 173 client requests");
  require(protocolMethodCount(ProtocolDirection::ServerRequest) == 11,
          "catalog has 11 server requests");
  require(protocolMethodCount(ProtocolDirection::ServerNotification) == 86,
          "catalog has 86 server notifications");
  require(protocolMethodCount(ProtocolDirection::ClientNotification) == 1,
          "catalog has one client notification");

  std::set<std::pair<int, std::string_view>> unique;
  std::size_t graphUpdates = 0;
  std::size_t operations = 0;
  std::size_t interactions = 0;
  std::size_t effects = 0;
  std::size_t neutral = 0;
  for (const MethodDescriptor &method : methods) {
    require(!method.method.empty(), "catalog method name is not empty");
    require(unique.emplace(static_cast<int>(method.direction), method.method)
                .second,
            "catalog direction/method key is unique");
    require(findProtocolMethod(method.direction, method.method).has_value(),
            "every catalog method is findable");
    switch (method.disposition) {
    case MessageDisposition::GraphUpdate:
      ++graphUpdates;
      break;
    case MessageDisposition::WorkerOperationResult:
      ++operations;
      break;
    case MessageDisposition::ReverseInteraction:
      ++interactions;
      break;
    case MessageDisposition::NoticeGraphUpdate:
      ++effects;
      break;
    case MessageDisposition::IntentionallyStateNeutral:
      ++neutral;
      break;
    }
  }
  require(graphUpdates == 75, "75 server notifications update graph state");
  require(operations == 174,
          "173 requests plus initialized are worker operations");
  require(interactions == 11, "all server requests are interactions");
  require(
      effects == 6,
      "six provider notices update graph state and request a typed UI effect");
  require(neutral == 5, "three new notifications and two internal raw-response events are neutral");
  require(!findProtocolMethod(ProtocolDirection::ServerNotification,
                              "unknown/method"),
          "unknown methods are not silently classified");
}

void everyKnownMethodDispatches() {
  std::uint64_t ordinal = 0;
  for (const MethodDescriptor &descriptor : protocolMethods()) {
    ++ordinal;
    NodeGraph graph;
    ProtocolUpdater updater(graph);
    const std::string suffix = std::to_string(ordinal);
    DecodedMessage message;
    message.kind = decodedKind(descriptor.direction);
    message.method = std::string(descriptor.method);
    message.payload = {
        {"semanticMarker", Value("marker-" + suffix)},
        {"threadId", Value("thread-" + suffix)},
        {"turnId", Value("turn-" + suffix)},
        {"itemId", Value("item-" + suffix)},
        {"targetItemId", Value("target-" + suffix)},
        {"reviewId", Value("review-" + suffix)},
        {"projectId", Value("project-" + suffix)},
        {"processId", Value("process-" + suffix)},
        {"watchId", Value("watch-" + suffix)},
        {"sessionId", Value("session-" + suffix)},
        {"realtimeSessionId", Value("realtime-" + suffix)},
        {"subscriptionId", Value("subscription-" + suffix)},
        {"importId", Value("import-" + suffix)},
        {"name", Value("name-" + suffix)},
        {"delta", Value("delta-" + suffix)},
        {"deltaBase64", Value("ZGVsdGE=")},
        {"stream", Value("stdout")},
        {"status", Value("running")},
        {"thread", Value(Value::Object{{"id", Value("thread-" + suffix)},
                                       {"turns", Value(Value::Array{})}})},
        {"turn", Value(Value::Object{{"id", Value("turn-" + suffix)},
                                     {"items", Value(Value::Array{})}})},
        {"item", Value(Value::Object{
                     {"id", Value("item-" + suffix)},
                     {"type", Value("agentMessage")},
                     {"realtimeSessionId", Value("realtime-" + suffix)}})},
        {"run", Value(Value::Object{{"id", Value("hook-" + suffix)},
                                    {"status", Value("running")}})},
        {"data", Value(Value::Array{Value(
                     Value::Object{{"id", Value("entry-" + suffix)},
                                   {"name", Value("entry-" + suffix)}})})},
        {"requestId", Value(std::int64_t{9000})}};
    if (descriptor.direction == ProtocolDirection::ClientRequest ||
        descriptor.direction == ProtocolDirection::ServerRequest)
      message.requestId.emplace(std::int64_t(ordinal));

    if (descriptor.direction == ProtocolDirection::ServerNotification &&
        descriptor.method == "thread/deleted") {
      auto write = graph.write();
      static_cast<void>(write.upsert({NodeKind::Thread, "thread-" + suffix}));
      static_cast<void>(write.finish());
    }
    if (descriptor.direction == ProtocolDirection::ServerNotification &&
        descriptor.method == "serverRequest/resolved") {
      message.expectedNode =
          updater
              .apply({DecodedMessageKind::ServerRequest,
                      "item/commandExecution/requestApproval",
                      ProtocolRequestId(9000),
                      Value::Object{{"threadId", Value("thread-" + suffix)}}})
              .primary;
    }

    const std::uint64_t before = graph.publishedRevision();
    const ApplyResult result = updater.apply(std::move(message));
    require(result.knownMethod, "known catalog method dispatches as known");
    require(result.disposition == descriptor.disposition,
            "dispatch returns the catalog disposition");
    if (descriptor.direction == ProtocolDirection::ClientRequest) {
      auto read = graph.tryRead();
      const auto state = result.primary ? read->state(result.primary) : nullptr;
      const Value *requestPayload = field(state, "requestPayload");
      const Value *marker =
          objectField(requestPayload ? requestPayload->asObject() : nullptr,
                      "semanticMarker");
      require(
          result.primary && result.primary->id().kind == NodeKind::Operation &&
              state && state->status == NodeStatus::Pending && marker &&
              marker->asString() && *marker->asString() == "marker-" + suffix,
          "every client request retains its payload in one pending "
          "operation");
      read.reset();
      const ApplyResult completed = updater.apply(
          {DecodedMessageKind::ClientResult, std::string(descriptor.method),
           ProtocolRequestId(static_cast<std::int64_t>(ordinal)),
           Value::Object{{"resultMarker", Value("result-" + suffix)}},
           result.primary});
      read = graph.tryRead();
      require(
          completed.knownMethod &&
              !read->find({NodeKind::Operation,
                           ProtocolRequestId(static_cast<std::int64_t>(ordinal))
                               .canonical()}),
          "every client result consumes its exact request correlation");
    } else if (descriptor.direction == ProtocolDirection::ServerRequest) {
      auto read = graph.tryRead();
      const auto state = result.primary ? read->state(result.primary) : nullptr;
      const Value *payload = field(state, "payload");
      const Value *marker = objectField(payload ? payload->asObject() : nullptr,
                                        "semanticMarker");
      require(
          result.primary &&
              result.primary->id().kind == NodeKind::Interaction && state &&
              state->status == NodeStatus::Pending && marker &&
              marker->asString() && *marker->asString() == "marker-" + suffix &&
              !read->related(result.primary, RelationKind::InteractionTarget)
                   .empty(),
          "every server request retains its payload and target relation");
      read.reset();
      const NodeRef interaction = result.primary;
      static_cast<void>(updater.resolveInteraction(interaction));
      read = graph.tryRead();
      require(!read->find(interaction->id()),
              "every reverse interaction resolves by exact NodeRef");
    } else if (descriptor.disposition ==
               MessageDisposition::IntentionallyStateNeutral) {
      require(result.change.empty(), "state-neutral method changes no nodes");
      require(graph.publishedRevision() == before,
              "state-neutral method does not publish a revision");
    } else {
      require(!result.change.empty() && graph.publishedRevision() > before,
              "state-bearing notification publishes concrete state: " +
                  std::string(descriptor.method));
    }
  }
}

void nestedEntitiesAndStreamsStayCurrent() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  Value::Object item{{"id", Value("item-1")},
                     {"type", Value("agentMessage")},
                     {"status", Value("running")}};
  Value::Object turn{{"id", Value("turn-1")},
                     {"status", Value("inProgress")},
                     {"items", Value(Value::Array{Value(item)})}};
  Value::Object thread{{"id", Value("thread-1")},
                       {"name", Value("Thread one")},
                       {"turns", Value(Value::Array{Value(turn)})}};
  ApplyResult started =
      updater.apply({DecodedMessageKind::ServerNotification, "thread/started",
                     std::nullopt, Value::Object{{"thread", Value(thread)}}});
  require(started.change.revision == 1,
          "one nested notification publishes one graph revision");

  NodeRef threadRef;
  NodeRef turnRef;
  NodeRef itemRef;
  {
    auto read = graph.tryRead();
    require(read.has_value(), "nested graph is readable");
    threadRef = read->find({NodeKind::Thread, "thread-1"});
    turnRef = findTurn(*read, "thread-1", "turn-1");
    itemRef = findItem(*read, "thread-1", "turn-1", "item-1");
    require(threadRef && turnRef && itemRef,
            "nested thread, turn, and item are indexed");
    require(read->parent(turnRef) == threadRef, "turn is linked to thread");
    require(read->parent(itemRef) == turnRef, "item is linked to turn");
    require(read->state(turnRef)->status == NodeStatus::Running,
            "typed status is normalized on the node");
  }

  for (const std::string_view delta : {"hello ", "world"}) {
    static_cast<void>(
        updater.apply({DecodedMessageKind::ServerNotification,
                       "item/agentMessage/delta", std::nullopt,
                       Value::Object{{"threadId", Value("thread-1")},
                                     {"turnId", Value("turn-1")},
                                     {"itemId", Value("item-1")},
                                     {"delta", Value(delta)}}}));
  }
  {
    auto read = graph.tryRead();
    const auto state = read->state(itemRef);
    const Value *stream = field(state, "text");
    require(stream && stream->asString() &&
                *stream->asString() == "hello world",
            "stream fragments append in arrival order on the item");
    require(!field(state, "item/agentMessage/delta"),
            "stream state uses its semantic field instead of a method key");
  }
}

void streamedTextIsBoundedAndReportsOmission() {
  constexpr std::size_t RetainedTailBytes = 192 * 1024;
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  Value::Array items{Value(Value::Object{{"id", Value("bounded-agent")},
                                         {"type", Value("agentMessage")}}),
                     Value(Value::Object{{"id", Value("bounded-reasoning")},
                                         {"type", Value("reasoning")}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("bounded-stream-thread")},
                {"turns", Value(Value::Array{Value(Value::Object{
                              {"id", Value("bounded-stream-turn")},
                              {"items", Value(std::move(items))}})})}})}}}));

  std::string firstChunk;
  firstChunk.reserve(300001);
  for (std::size_t index = 0; index < 100000; ++index)
    firstChunk.append("\xE2\x82\xAC");
  firstChunk.push_back('x');
  const std::size_t firstChunkBytes = firstChunk.size();
  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "item/agentMessage/delta", std::nullopt,
                     Value::Object{{"threadId", Value("bounded-stream-thread")},
                                   {"turnId", Value("bounded-stream-turn")},
                                   {"itemId", Value("bounded-agent")},
                                   {"delta", Value(std::move(firstChunk))}}}));

  const auto retentionCounts = [](const std::shared_ptr<const NodeState> &state,
                                  std::string_view retainedField) {
    const Value *retention = field(state, "textRetention");
    const Value *entry =
        objectField(retention ? retention->asObject() : nullptr, retainedField);
    const Value *discarded =
        objectField(entry ? entry->asObject() : nullptr, "discardedBytes");
    const Value *retained =
        objectField(entry ? entry->asObject() : nullptr, "retainedBytes");
    return std::pair{
        discarded && discarded->asUInt64() ? *discarded->asUInt64() : 0U,
        retained && retained->asUInt64() ? *retained->asUInt64() : 0U};
  };

  {
    auto read = graph.tryRead();
    const NodeRef item = findItem(*read, "bounded-stream-thread",
                                  "bounded-stream-turn", "bounded-agent");
    const auto state = read->state(item);
    const std::string *text = field(state, "text")->asString();
    const auto [discarded, retained] = retentionCounts(state, "text");
    require(text && !text->empty() && text->size() <= RetainedTailBytes &&
                (static_cast<unsigned char>(text->front()) & 0xc0U) != 0x80U &&
                text->back() == 'x' && retained == text->size() &&
                discarded + retained == firstChunkBytes,
            "large agent deltas retain a UTF-8-aligned bounded tail and exact "
            "omission metadata");
  }

  std::string secondChunk(100 * 1024, 'z');
  const std::size_t totalAgentBytes = firstChunkBytes + secondChunk.size();
  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "item/agentMessage/delta", std::nullopt,
                     Value::Object{{"threadId", Value("bounded-stream-thread")},
                                   {"turnId", Value("bounded-stream-turn")},
                                   {"itemId", Value("bounded-agent")},
                                   {"delta", Value(std::move(secondChunk))}}}));
  {
    auto read = graph.tryRead();
    const auto state =
        read->state(findItem(*read, "bounded-stream-thread",
                             "bounded-stream-turn", "bounded-agent"));
    const std::string *text = field(state, "text")->asString();
    const auto [discarded, retained] = retentionCounts(state, "text");
    require(text && text->size() <= RetainedTailBytes &&
                retained == text->size() &&
                discarded + retained == totalAgentBytes,
            "successive stream truncations accumulate exact omitted bytes "
            "without growing current node state");
  }

  std::string reasoningChunk(270 * 1024, 'r');
  const std::size_t reasoningBytes = reasoningChunk.size();
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "item/reasoning/summaryTextDelta", std::nullopt,
       Value::Object{{"threadId", Value("bounded-stream-thread")},
                     {"turnId", Value("bounded-stream-turn")},
                     {"itemId", Value("bounded-reasoning")},
                     {"summaryIndex", Value(std::uint64_t{0})},
                     {"delta", Value(std::move(reasoningChunk))}}}));
  {
    auto read = graph.tryRead();
    const auto state =
        read->state(findItem(*read, "bounded-stream-thread",
                             "bounded-stream-turn", "bounded-reasoning"));
    const Value::Array *summary = field(state, "summary")->asArray();
    const std::string *text =
        summary && !summary->empty() ? summary->front().asString() : nullptr;
    const auto [discarded, retained] = retentionCounts(state, "summary");
    require(summary && summary->size() == 1 && text &&
                text->size() <= RetainedTailBytes && retained == text->size() &&
                discarded + retained == reasoningBytes,
            "indexed reasoning streams retain one bounded tail with omission "
            "metadata");
  }
  const std::uint64_t beforeSparseIndex = graph.publishedRevision();
  const ApplyResult sparseIndex =
      updater.apply({DecodedMessageKind::ServerNotification,
                     "item/reasoning/summaryTextDelta", std::nullopt,
                     Value::Object{{"threadId", Value("bounded-stream-thread")},
                                   {"turnId", Value("bounded-stream-turn")},
                                   {"itemId", Value("bounded-reasoning")},
                                   {"summaryIndex", Value(std::uint64_t{5000})},
                                   {"delta", Value("ignored")}}});
  require(sparseIndex.change.empty() &&
              graph.publishedRevision() == beforeSparseIndex,
          "an out-of-range text index cannot allocate an unbounded sparse "
          "array or publish a false change");

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("bounded-stream-thread")},
           {"turnId", Value("bounded-stream-turn")},
           {"item", Value(Value::Object{{"id", Value("bounded-agent")},
                                        {"type", Value("agentMessage")},
                                        {"text", Value("complete text")}})}}}));
  {
    auto read = graph.tryRead();
    const auto state =
        read->state(findItem(*read, "bounded-stream-thread",
                             "bounded-stream-turn", "bounded-agent"));
    require(field(state, "text") && field(state, "text")->asString() &&
                *field(state, "text")->asString() == "complete text" &&
                !field(state, "textRetention"),
            "authoritative completion replaces the stream tail and clears its "
            "obsolete truncation notice");
  }
}

void longStreamingDeltasStayBoundedInStateAndCost() {
  constexpr std::size_t MaximumRetainedBytes = 256 * 1024;
  constexpr std::size_t WarmupDeltas = 4097;
  constexpr std::size_t FirstMeasuredDeltas = 1024;
  constexpr std::size_t SecondMeasuredDeltas = 2048;
  const std::string chunk(64, 's');

  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("long-stream-thread")},
                {"turns",
                 Value(Value::Array{Value(Value::Object{
                     {"id", Value("long-stream-turn")},
                     {"items",
                      Value(Value::Array{Value(Value::Object{
                          {"id", Value("long-stream-item")},
                          {"type", Value("agentMessage")}})})}})})}})}}}));
  const std::uint64_t initialRevision = graph.publishedRevision();

  const auto append = [&](std::size_t count) {
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < count; ++index)
      static_cast<void>(updater.apply(
          {DecodedMessageKind::ServerNotification, "item/agentMessage/delta",
           std::nullopt,
           Value::Object{{"threadId", Value("long-stream-thread")},
                         {"turnId", Value("long-stream-turn")},
                         {"itemId", Value("long-stream-item")},
                         {"delta", Value(chunk)}}}));
    return std::chrono::steady_clock::now() - started;
  };

  static_cast<void>(append(WarmupDeltas));
  const auto firstElapsed = append(FirstMeasuredDeltas);
  const auto secondElapsed = append(SecondMeasuredDeltas);
  const auto allowance = firstElapsed * 3 + std::chrono::milliseconds(25);

  auto read = graph.tryRead();
  const NodeRef item = read ? findItem(*read, "long-stream-thread",
                                       "long-stream-turn", "long-stream-item")
                            : NodeRef{};
  const auto state = item ? read->state(item) : nullptr;
  const Value *textValue = field(state, "text");
  const std::string *text = textValue ? textValue->asString() : nullptr;
  const Value *retentionValue = field(state, "textRetention");
  const Value *entry = objectField(
      retentionValue ? retentionValue->asObject() : nullptr, "text");
  const Value *discarded =
      objectField(entry ? entry->asObject() : nullptr, "discardedBytes");
  const std::uint64_t totalBytes =
      static_cast<std::uint64_t>(WarmupDeltas + FirstMeasuredDeltas +
                                 SecondMeasuredDeltas) *
      chunk.size();
  require(
      text && text->size() <= MaximumRetainedBytes && discarded &&
          discarded->asUInt64() &&
          *discarded->asUInt64() + text->size() == totalBytes &&
          graph.publishedRevision() == initialRevision + WarmupDeltas +
                                           FirstMeasuredDeltas +
                                           SecondMeasuredDeltas &&
          codexui::testing::timingLimit(secondElapsed <= allowance),
      "long streaming publishes once per input with bounded retained text and "
      "approximately linear steady-state cost");
  std::cout
      << "long-stream steady-state ns: "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(firstElapsed)
             .count()
      << " / "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(secondElapsed)
             .count()
      << '\n';
}

void scopedProviderIdentityCannotCrossParents() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  const auto startItem = [&](std::string threadId, std::string turnId,
                             std::string marker) {
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
         Value::Object{
             {"threadId", Value(threadId)},
             {"turnId", Value(turnId)},
             {"item", Value(Value::Object{{"id", Value("shared-item")},
                                          {"marker", Value(marker)},
                                          {"status", Value("running")}})}}}));
  };
  startItem("thread-a", "shared-turn", "from-a");
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("thread-b")},
           {"turn", Value(Value::Object{{"id", Value("shared-turn")},
                                        {"status", Value("running")}})}}}));
  startItem("thread-b", "shared-turn", "from-b");
  startItem("thread-a", "second-turn", "from-a-second");

  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "item/agentMessage/delta", std::nullopt,
                     Value::Object{{"threadId", Value("thread-b")},
                                   {"turnId", Value("shared-turn")},
                                   {"itemId", Value("shared-item")},
                                   {"delta", Value("only-b")}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("thread-b")},
           {"turnId", Value("shared-turn")},
           {"item", Value(Value::Object{{"id", Value("shared-item")},
                                        {"marker", Value("final-b")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("thread-b")},
           {"turn", Value(Value::Object{{"id", Value("shared-turn")}})}}}));

  auto read = graph.tryRead();
  const NodeRef turnA = findTurn(*read, "thread-a", "shared-turn");
  const NodeRef turnB = findTurn(*read, "thread-b", "shared-turn");
  const NodeRef itemA =
      findItem(*read, "thread-a", "shared-turn", "shared-item");
  const NodeRef itemB =
      findItem(*read, "thread-b", "shared-turn", "shared-item");
  const NodeRef secondTurnItem =
      findItem(*read, "thread-a", "second-turn", "shared-item");
  require(turnA && turnB && turnA != turnB && itemA && itemB &&
              secondTurnItem && itemA != itemB && itemA != secondTurnItem,
          "raw turn and item IDs are scoped by every containing parent");
  require(read->parent(turnA)->id().canonical == "thread-a" &&
              read->parent(turnB)->id().canonical == "thread-b" &&
              read->parent(itemA) == turnA && read->parent(itemB) == turnB,
          "same raw IDs never reparent a node from another thread");
  require(protocolCanonicalId(*read->state(turnB), turnB) == "shared-turn" &&
              protocolCanonicalId(*read->state(itemB), itemB) ==
                  "shared-item" &&
              field(read->state(itemA), "text") == nullptr &&
              field(read->state(itemB), "text") &&
              *field(read->state(itemB), "text")->asString() == "only-b",
          "scoped nodes retain raw boundary IDs and isolate stream updates");
  require(read->state(itemA)->status == NodeStatus::Running &&
              read->state(itemB)->status == NodeStatus::Completed &&
              read->state(turnB)->status == NodeStatus::Completed,
          "completion notifications advance existing Running nodes");
  require(!read->find({NodeKind::Turn, "shared-turn"}) &&
              !read->find({NodeKind::Item, "shared-item"}),
          "provider-scoped entities never leak into raw global indexes");
  require(scopedTurnNodeId("a", "b:c") != scopedTurnNodeId("a:b", "c") &&
              scopedItemNodeId(scopedTurnNodeId("a", "b:c"), "d:e") !=
                  scopedItemNodeId(scopedTurnNodeId("a:b", "c"), "e"),
          "length-prefixed scope encoding is collision-safe");
}

void activeTurnRelationTracksLifecycle() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"turn", Value(Value::Object{{"id", Value("active-turn")},
                                        {"status", Value("inProgress")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    const NodeRef turn = findTurn(*read, "active-thread", "active-turn");
    require(thread && turn &&
                read->related(thread, RelationKind::ActiveTurn) ==
                    std::vector<NodeRef>{turn},
            "turn start records the current active turn directly");
  }

  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "thread/status/changed", std::nullopt,
                     Value::Object{{"threadId", Value("active-thread")},
                                   {"status", Value("active")}}}));
  for (const std::string_view method :
       {"thread/archived", "thread/unarchived"}) {
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, std::string(method),
         std::nullopt, Value::Object{{"threadId", Value("active-thread")}}}));
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    const NodeRef turn = findTurn(*read, "active-thread", "active-turn");
    const auto state = read->state(thread);
    const Value *status = field(state, "status");
    const Value *archived = field(state, "archived");
    require(thread && turn && state->status == NodeStatus::Running && status &&
                status->asString() && *status->asString() == "active" &&
                archived && archived->asBool() &&
                *archived->asBool() == (method == "thread/archived") &&
                read->related(thread, RelationKind::ActiveTurn) ==
                    std::vector<NodeRef>{turn},
            "archive lifecycle changes visibility without replacing status "
            "or active-turn authority");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/status/changed",
       std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"status", Value(Value::Object{{"type", Value("idle")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    require(thread && read->state(thread)->status == NodeStatus::Completed &&
                read->related(thread, RelationKind::ActiveTurn).empty(),
            "object-shaped idle thread status normalizes typed state and "
            "clears the direct active-turn relation");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"turn", Value(Value::Object{{"id", Value("active-turn")},
                                        {"status", Value("inProgress")}})}}}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"turn", Value(Value::Object{{"id", Value("active-turn")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    require(thread && read->related(thread, RelationKind::ActiveTurn).empty(),
            "turn completion clears the direct active-turn relation even "
            "when the payload omits status");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"turn", Value(Value::Object{{"id", Value("closing-turn")},
                                        {"status", Value("inProgress")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/closed", std::nullopt,
       Value::Object{{"threadId", Value("active-thread")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    const Value *status = field(read->state(thread), "status");
    require(thread && read->state(thread)->status == NodeStatus::NotLoaded &&
                status && status->asString() &&
                *status->asString() == "notLoaded" &&
                read->related(thread, RelationKind::ActiveTurn).empty(),
            "closing a thread clears its active turn and converges both "
            "typed and protocol-facing status");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/status/changed",
       std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"status", Value(Value::Object{{"type", Value("systemError")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    require(thread && read->state(thread)->status == NodeStatus::Failed,
            "object-shaped systemError status normalizes to typed failure");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("active-thread")},
           {"turn", Value(Value::Object{{"id", Value("stale-active")},
                                        {"status", Value("inProgress")}})}}}));
  NodeRef staleActive;
  {
    auto read = graph.tryRead();
    staleActive = findTurn(*read, "active-thread", "stale-active");
  }
  Value::Array replacementTurns{Value(Value::Object{
      {"id", Value("replacement-turn")}, {"status", Value("completed")}})};
  const ApplyResult replacement = applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/read",
       ProtocolRequestId("active-thread-replacement"),
       Value::Object{
           {"thread", Value(Value::Object{
                          {"id", Value("active-thread")},
                          {"turns", Value(std::move(replacementTurns))}})}}});
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "active-thread"});
    require(thread && staleActive &&
                !findTurn(*read, "active-thread", "stale-active") &&
                !read->live(staleActive) &&
                std::ranges::find(replacement.change.removed, staleActive) !=
                    replacement.change.removed.end() &&
                read->related(thread, RelationKind::ActiveTurn).empty(),
            "authoritative history replacement retires an omitted active "
            "turn and clears it as the current action target");
  }
}

void effectiveThreadSettingsConvergeAcrossWireShapes() {
  {
    NodeGraph precedenceGraph;
    ProtocolUpdater precedenceUpdater(precedenceGraph);
    static_cast<void>(applyCorrelatedResult(
        precedenceUpdater,
        {DecodedMessageKind::ClientResult, "thread/resume",
         ProtocolRequestId("settings-precedence"),
         Value::Object{{"thread", Value(Value::Object{
                                      {"id", Value("settings-precedence")},
                                      {"model", Value("nested-model")},
                                      {"reasoningEffort", Value("low")}})},
                       {"model", Value("top-level-model")},
                       {"effort", Value("high")}}}));
    auto read = precedenceGraph.tryRead();
    const NodeRef thread =
        read->find({NodeKind::Thread, "settings-precedence"});
    const auto state = read->state(thread);
    require(thread && field(state, "model") &&
                *field(state, "model")->asString() == "top-level-model" &&
                field(state, "effort") &&
                *field(state, "effort")->asString() == "high" &&
                !field(state, "reasoningEffort"),
            "thread resume wrapper settings override conflicting nested "
            "thread settings");
  }

  {
    NodeGraph aliasGraph;
    ProtocolUpdater aliasUpdater(aliasGraph);
    static_cast<void>(applyCorrelatedResult(
        aliasUpdater,
        {DecodedMessageKind::ClientResult, "thread/resume",
         ProtocolRequestId("settings-alias-no-op"),
         Value::Object{
             {"thread", Value(Value::Object{{"id", Value("settings-alias-no-op")}})},
             {"reasoningEffort", Value("medium")}}}));
    static_cast<void>(aliasUpdater.apply(
        {DecodedMessageKind::ServerNotification, "thread/settings/updated",
         std::nullopt,
         Value::Object{{"threadId", Value("settings-alias-no-op")},
                       {"threadSettings", Value(Value::Object{{"model", Value("gpt")}})}},
         {}, std::int64_t{40}}));
    static_cast<void>(aliasUpdater.apply(
        {DecodedMessageKind::ServerNotification, "thread/settings/updated",
         std::nullopt,
         Value::Object{{"threadId", Value("settings-alias-no-op")},
                       {"threadSettings",
                        Value(Value::Object{{"effort", Value("medium")}})}},
         {}, std::int64_t{50}}));
    static_cast<void>(aliasUpdater.apply(
        {DecodedMessageKind::ServerNotification, "thread/settings/updated",
         std::nullopt,
         Value::Object{
             {"threadId", Value("settings-alias-no-op")},
             {"threadSettings", Value(Value::Object{
                                    {"reasoningEffort", Value("medium")}})}},
         {}, std::int64_t{60}}));
    auto read = aliasGraph.tryRead();
    const auto state = read->state(
        read->find({NodeKind::Thread, "settings-alias-no-op"}));
    require(field(state, "reasoningEffort") && !field(state, "effort") &&
                field(state, "localActivityAt") &&
                *field(state, "localActivityAt")->asInt64() == 40,
            "equivalent alias migrations advance acknowledgement but not "
            "activity");
  }

  for (const std::string_view method :
       {std::string_view("thread/start"), std::string_view("thread/resume"),
        std::string_view("thread/fork")}) {
    NodeGraph staleGraph;
    ProtocolUpdater staleUpdater(staleGraph);
    const std::string threadId = "stale-" + std::string(method.substr(7));
    const ProtocolRequestId requestId(threadId);
    const ApplyResult request = staleUpdater.apply(
        {DecodedMessageKind::ClientRequest, std::string(method), requestId,
         Value::Object{{"threadId", Value(threadId)}}});
    static_cast<void>(staleUpdater.apply(
        {DecodedMessageKind::ServerNotification, "thread/settings/updated",
         std::nullopt,
         Value::Object{
             {"threadId", Value(threadId)},
             {"threadSettings",
              Value(Value::Object{{"model", Value("notified-model")},
                                  {"reasoningEffort", Value("high")}})}}}));
    static_cast<void>(staleUpdater.apply(
        {DecodedMessageKind::ClientResult, std::string(method), requestId,
         Value::Object{{"thread", Value(Value::Object{
                                      {"id", Value(threadId)},
                                      {"name", Value("result name")},
                                      {"model", Value("nested-stale-model")},
                                      {"effort", Value("low")}})},
                       {"model", Value("wrapper-stale-model")},
                       {"effort", Value("medium")},
                       {"serviceTier", Value("result-tier")}},
         request.primary}));
    auto read = staleGraph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, threadId});
    const auto state = read->state(thread);
    require(thread && field(state, "model") &&
                *field(state, "model")->asString() == "notified-model" &&
                field(state, "reasoningEffort") &&
                *field(state, "reasoningEffort")->asString() == "high" &&
                !field(state, "effort") && field(state, "serviceTier") &&
                *field(state, "serviceTier")->asString() == "result-tier" &&
                field(state, "name") &&
                *field(state, "name")->asString() == "result name",
            std::string(method) +
                " result preserves settings notified after dispatch");
  }

  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/resume",
       ProtocolRequestId("settings-resume"),
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("settings-thread")}})},
           {"model", Value("gpt-current")},
           {"collaborationMode", Value(Value::Object{{"mode", Value("plan")},
                {"settings", Value(Value::Object{{"model", Value("gpt-current")},
                    {"reasoning_effort", Value("high")}, {"developer_instructions", Value(nullptr)}})}})},
           {"reasoningEffort", Value("high")},
           {"approvalPolicy", Value("never")},
           {"sandbox", Value("workspaceWrite")},
           {"activePermissionProfile", Value("trusted")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const auto *collaboration = field(state, "collaborationMode");
    const auto *mode = collaboration && collaboration->asObject()
                           ? valueMember(*collaboration->asObject(), "mode") : nullptr;
    require(thread && mode && mode->asString() && *mode->asString() == "plan" &&
                field(state, "model") &&
                *field(state, "model")->asString() == "gpt-current" &&
                field(state, "reasoningEffort") &&
                *field(state, "reasoningEffort")->asString() == "high" &&
                field(state, "approvalPolicy") &&
                *field(state, "approvalPolicy")->asString() == "never" &&
                field(state, "sandbox") &&
                *field(state, "sandbox")->asString() == "workspaceWrite" &&
                field(state, "activePermissionProfile") &&
                *field(state, "activePermissionProfile")->asString() ==
                    "trusted",
            "thread resume wrapper settings become direct current thread "
            "state");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{
           {"threadId", Value("settings-thread")},
           {"threadSettings",
            Value(Value::Object{{"model", Value("gpt-next")},
                                {"effort", Value("medium")},
                                {"sandboxPolicy", Value("readOnly")},
                                {"personality", Value("friendly")},
                                {"futureSetting", Value("retained")}})}},
       {}, std::int64_t{40}}));
  std::uint64_t firstSettingsRevision = 0;
  std::uint64_t firstModelAcknowledgement = 0;
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    firstSettingsRevision =
        revision && revision->asUInt64() ? *revision->asUInt64() : 0;
    firstModelAcknowledgement = settingAcknowledgedAt(state, "model");
    const Value *acknowledgements = field(state, "settingsAcknowledgements");
    const Value::Object *acknowledgementObject =
        acknowledgements ? acknowledgements->asObject() : nullptr;
    require(field(state, "model") &&
                *field(state, "model")->asString() == "gpt-next" &&
                field(state, "effort") &&
                *field(state, "effort")->asString() == "medium" &&
                !field(state, "reasoningEffort") &&
                field(state, "sandboxPolicy") &&
                *field(state, "sandboxPolicy")->asString() == "readOnly" &&
                !field(state, "sandbox") && field(state, "futureSetting") &&
                *field(state, "futureSetting")->asString() == "retained" &&
                firstSettingsRevision != 0 && firstModelAcknowledgement != 0 &&
                acknowledgementObject && acknowledgementObject->size() == 4 &&
                field(state, "localActivityAt") &&
                *field(state, "localActivityAt")->asInt64() == 40,
            "modern settings merge sparsely, retire stale aliases, retain "
            "forward fields, and bound acknowledgement concepts");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{
           {"threadId", Value("settings-thread")},
           {"threadSettings",
            Value(Value::Object{{"personality", Value(nullptr)}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    require(field(state, "model") &&
                *field(state, "model")->asString() == "gpt-next" &&
                !field(state, "personality") &&
                settingAcknowledgedAt(state, "personality") >
                    firstSettingsRevision &&
                settingAcknowledgedAt(state, "model") ==
                    firstModelAcknowledgement &&
                revision && revision->asUInt64() &&
                *revision->asUInt64() > firstSettingsRevision,
            "sparse settings retain prior facts and acknowledgement epochs "
            "while merging explicit null");
  }

  std::uint64_t equalAcknowledgementRevision = 0;
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("settings-thread")},
           {"threadSettings",
            Value(Value::Object{{"model", Value("gpt-next")}})}},
       {}, std::int64_t{50}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    equalAcknowledgementRevision =
        revision && revision->asUInt64() ? *revision->asUInt64() : 0;
    require(equalAcknowledgementRevision > firstSettingsRevision &&
                settingAcknowledgedAt(state, "model") >
                    firstModelAcknowledgement &&
                field(state, "localActivityAt") &&
                *field(state, "localActivityAt")->asInt64() == 40,
            "an equal-value settings notification advances its cumulative "
            "acknowledgement epoch without advancing conversation activity");
  }

  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/list",
       ProtocolRequestId("unchanged-settings-list"),
       Value::Object{{"data", Value(Value::Array{Value(Value::Object{
                                  {"id", Value("settings-thread")},
                                  {"model", Value("gpt-next")},
                                  {"effort", Value("medium")},
                                  {"sandboxPolicy", Value("readOnly")}})})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    require(revision && revision->asUInt64() &&
                *revision->asUInt64() == equalAcknowledgementRevision &&
                settingAcknowledgedAt(state, "model") ==
                    equalAcknowledgementRevision,
            "an unchanged list snapshot neither advances settings authority "
            "nor erases a provider acknowledgement");
  }

  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/list",
       ProtocolRequestId("changed-settings-list"),
       Value::Object{{"data", Value(Value::Array{Value(Value::Object{
                                  {"id", Value("settings-thread")},
                                  {"serviceTier", Value("flex")}})})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    require(field(state, "serviceTier") &&
                *field(state, "serviceTier")->asString() == "flex" &&
                revision && revision->asUInt64() &&
                *revision->asUInt64() > equalAcknowledgementRevision &&
                settingAcknowledgedAt(state, "model") ==
                    equalAcknowledgementRevision &&
                settingAcknowledgedAt(state, "serviceTier") == 0,
            "a changed setting nested in a thread/list row advances the "
            "effective authority without impersonating an acknowledgement");
  }

  const ProtocolRequestId staleListId("stale-settings-list");
  const ApplyResult staleListRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/list", staleListId, {}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("settings-thread")},
                     {"threadSettings",
                      Value(Value::Object{{"effort", Value("medium")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("settings-thread")},
                     {"threadSettings",
                      Value(Value::Object{{"summary", Value("concise")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/list", staleListId,
       Value::Object{{"data", Value(Value::Array{Value(Value::Object{
                                  {"id", Value("settings-thread")},
                                  {"effort", Value("high")},
                                  {"serviceTier", Value("priority")}})})}},
       staleListRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    require(field(state, "effort") &&
                *field(state, "effort")->asString() == "medium" &&
                field(state, "summary") &&
                *field(state, "summary")->asString() == "concise" &&
                field(state, "serviceTier") &&
                *field(state, "serviceTier")->asString() == "priority" &&
                settingAcknowledgedAt(state, "effort") != 0 &&
                settingAcknowledgedAt(state, "summary") != 0,
            "a delayed thread/list snapshot preserves coalesced "
            "acknowledgements while accepting unrelated settings");
  }

  const ProtocolRequestId staleReadId("stale-settings-read");
  const ApplyResult staleReadRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", staleReadId,
       Value::Object{{"threadId", Value("settings-thread")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("settings-thread")},
                     {"threadSettings",
                      Value(Value::Object{
                          {"reasoningEffort", Value("low")},
                          {"sandboxPolicy", Value("dangerFullAccess")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", staleReadId,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("settings-thread")},
                                          {"effort", Value("high")},
                                          {"sandbox", Value("readOnly")}})}},
       staleReadRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    require(field(state, "reasoningEffort") &&
                *field(state, "reasoningEffort")->asString() == "low" &&
                !field(state, "effort") && field(state, "sandboxPolicy") &&
                *field(state, "sandboxPolicy")->asString() ==
                    "dangerFullAccess" &&
                !field(state, "sandbox"),
            "a delayed read cannot overwrite either spelling of a setting "
            "alias changed after its request");
  }

  const ProtocolRequestId acceptedReadId("accepted-settings-read");
  const ApplyResult acceptedReadRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", acceptedReadId,
       Value::Object{{"threadId", Value("settings-thread")}}});
  const ApplyResult acceptedRead = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", acceptedReadId,
       Value::Object{{"thread", Value(Value::Object{
                                    {"id", Value("settings-thread")},
                                    {"effort", Value("medium")},
                                    {"sandbox", Value("workspaceWrite")}})}},
       acceptedReadRequest.primary});
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    const Value *revision = field(state, "settingsRevision");
    require(field(state, "effort") &&
                *field(state, "effort")->asString() == "medium" &&
                !field(state, "reasoningEffort") && field(state, "sandbox") &&
                *field(state, "sandbox")->asString() == "workspaceWrite" &&
                !field(state, "sandboxPolicy") && revision &&
                revision->asUInt64() &&
                *revision->asUInt64() == acceptedRead.change.revision,
            "an accepted read updates each setting concept once, retires its "
            "prior aliases, and publishes one settings revision");
  }

  const ProtocolRequestId equalReadId("equal-settings-read");
  const ApplyResult equalReadRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", equalReadId,
       Value::Object{{"threadId", Value("settings-thread")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/settings/updated",
       std::nullopt,
       Value::Object{
           {"threadId", Value("settings-thread")},
           {"threadSettings",
            Value(Value::Object{{"effort", Value("medium")},
                                {"sandbox", Value("workspaceWrite")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", equalReadId,
       Value::Object{{"thread", Value(Value::Object{
                                    {"id", Value("settings-thread")},
                                    {"reasoningEffort", Value("high")},
                                    {"sandboxPolicy", Value("readOnly")}})}},
       equalReadRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "settings-thread"});
    const auto state = read->state(thread);
    require(field(state, "effort") &&
                *field(state, "effort")->asString() == "medium" &&
                !field(state, "reasoningEffort") && field(state, "sandbox") &&
                *field(state, "sandbox")->asString() == "workspaceWrite" &&
                !field(state, "sandboxPolicy"),
            "a delayed read cannot overwrite an equal-value authoritative "
            "update whose field revision did not move");
  }
}

void threadItemPagesMaintainScopedContainmentAndOrder() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const ProtocolRequestId firstId("items-page-one");
  const ApplyResult firstRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/items/list", firstId,
       Value::Object{{"threadId", Value("items-thread")},
                     {"turnId", Value("items-turn")},
                     {"sortDirection", Value("desc")}}});
  Value::Array firstPage{
      Value(Value::Object{
          {"turnId", Value("items-turn")},
          {"startedAtMs", Value(std::uint64_t{10})},
          {"completedAtMs", Value(std::uint64_t{20})},
          {"item", Value(Value::Object{{"id", Value("newer-item")},
                                       {"type", Value("agentMessage")}})}}),
      Value(Value::Object{
          {"turnId", Value("items-turn")},
          {"item", Value(Value::Object{{"id", Value("older-item")},
                                       {"type", Value("userMessage")}})}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/items/list", firstId,
       Value::Object{{"data", Value(std::move(firstPage))},
                     {"nextCursor", Value("older-page")}},
       firstRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef turn = findTurn(*read, "items-thread", "items-turn");
    const NodeRef older =
        findItem(*read, "items-thread", "items-turn", "older-item");
    const auto state = read->state(turn);
    const auto newerState = read->state(findItem(*read, "items-thread", "items-turn", "newer-item"));
    require(field(newerState, "startedAtMs") && field(newerState, "startedAtMs")->asUInt64() &&
                *field(newerState, "startedAtMs")->asUInt64() == 10 &&
                field(newerState, "completedAtMs") && field(newerState, "completedAtMs")->asUInt64() &&
                *field(newerState, "completedAtMs")->asUInt64() == 20 && turn &&
                protocolIds(*read, read->children(turn)) ==
                    std::vector<std::string>{"older-item", "newer-item"} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{older} &&
                field(state, "itemsHistoryHasMore") &&
                *field(state, "itemsHistoryHasMore")->asBool() &&
                field(state, "itemsHistoryNextCursor") &&
                *field(state, "itemsHistoryNextCursor")->asString() ==
                    "older-page",
            "thread/items/list decodes entry containment, canonicalizes a "
            "descending page, and retains its cursor on the addressed turn");
  }

  const ProtocolRequestId secondId("items-page-two");
  const ApplyResult secondRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/items/list", secondId,
       Value::Object{{"threadId", Value("items-thread")},
                     {"turnId", Value("items-turn")},
                     {"cursor", Value("older-page")},
                     {"sortDirection", Value("desc")}}});
  Value::Array secondPage{Value(Value::Object{
      {"turnId", Value("items-turn")},
      {"item", Value(Value::Object{{"id", Value("oldest-item")},
                                   {"type", Value("userMessage")}})}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/items/list", secondId,
       Value::Object{{"data", Value(std::move(secondPage))},
                     {"nextCursor", Value(nullptr)},
                     {"backwardsCursor", Value("newer-page")}},
       secondRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef turn = findTurn(*read, "items-thread", "items-turn");
    const NodeRef oldest =
        findItem(*read, "items-thread", "items-turn", "oldest-item");
    const auto state = read->state(turn);
    require(protocolIds(*read, read->children(turn)) ==
                    std::vector<std::string>{"oldest-item", "older-item",
                                             "newer-item"} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{oldest} &&
                field(state, "itemsHistoryHasMore") &&
                !*field(state, "itemsHistoryHasMore")->asBool() &&
                !field(state, "itemsHistoryNextCursor") &&
                field(state, "itemsHistoryBackwardsCursor") &&
                *field(state, "itemsHistoryBackwardsCursor")->asString() ==
                    "newer-page",
            "later item pages prepend without rebuilding or duplicating the "
            "current turn order");
  }

  const ProtocolRequestId delayedId("items-page-delayed");
  const ApplyResult delayedRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/items/list", delayedId,
       Value::Object{{"threadId", Value("items-thread")},
                     {"turnId", Value("items-turn")},
                     {"cursor", Value("delayed-page")},
                     {"sortDirection", Value("desc")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("items-thread")},
           {"turnId", Value("items-turn")},
           {"completedAtMs", Value(std::uint64_t{90})},
           {"item", Value(Value::Object{{"id", Value("newer-item")},
                                        {"type", Value("agentMessage")},
                                        {"text", Value("newer live text")}})}}}));
  Value::Array delayedPage{Value(Value::Object{
      {"turnId", Value("items-turn")},
      {"startedAtMs", Value(nullptr)},
      {"completedAtMs", Value(std::uint64_t{30})},
      {"item", Value(Value::Object{{"id", Value("newer-item")},
                                   {"type", Value("agentMessage")},
                                   {"status", Value("inProgress")},
                                   {"text", Value("stale page text")}})}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/items/list", delayedId,
       Value::Object{{"data", Value(std::move(delayedPage))},
                     {"nextCursor", Value(nullptr)}},
       delayedRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef item =
        findItem(*read, "items-thread", "items-turn", "newer-item");
    const auto state = read->state(item);
    const Value *completedAt = field(state, "completedAtMs");
    const Value *startedAt = field(state, "startedAtMs");
    require(item && state->status == NodeStatus::Completed &&
                field(state, "text") && field(state, "text")->asString() &&
                *field(state, "text")->asString() == "newer live text" &&
                startedAt && startedAt->asUInt64() && *startedAt->asUInt64() == 10 &&
                completedAt && completedAt->asUInt64() &&
                *completedAt->asUInt64() == 90,
            "a delayed item page cannot overwrite post-request lifecycle "
            "fields or status");
  }
}

void rootOrderAndThreadHierarchyAreExplicit() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  for (const std::string_view id : {"retained-a", "retained-b"}) {
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
         Value::Object{{"thread", Value(Value::Object{{"id", Value(id)}})}}}));
  }

  const ProtocolRequestId listId("ordered-list");
  Value::Array listed{
      Value(Value::Object{{"id", Value("provider-a")}}),
      Value(Value::Object{{"id", Value("structural-child")},
                          {"parentThreadId", Value("structural-parent")}}),
      Value(Value::Object{{"id", Value("structural-parent")},
                          {"parentThreadId", Value(nullptr)}}),
      Value(Value::Object{{"id", Value("provider-b")}}),
      Value(Value::Object{{"id", Value("provider-a")}})};
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "thread/list", listId,
                Value::Object{{"data", Value(std::move(listed))}}}));

  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef parent = read->find({NodeKind::Thread, "structural-parent"});
    const NodeRef child = read->find({NodeKind::Thread, "structural-child"});
    require(runtime && canonicalIds(
                           read->related(runtime, RelationKind::RootThread)) ==
                           std::vector<std::string>{
                               "provider-a", "structural-parent", "provider-b",
                               "retained-b", "retained-a"},
            "thread/list replaces the provider prefix and preserves one "
            "ordered retained tail");
    require(parent && child &&
                canonicalIds(read->related(
                    parent, RelationKind::StructuralChildThread)) ==
                    std::vector<std::string>{"structural-child"} &&
                read->related(child, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{parent},
            "parentThreadId creates direct structural and owner relations");
  }

  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/fork",
       ProtocolRequestId("fork-result"),
       Value::Object{
           {"thread", Value(Value::Object{
                          {"id", Value("fork-child")},
                          {"forkedFromId", Value("structural-parent")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef parent = read->find({NodeKind::Thread, "structural-parent"});
    const NodeRef fork = read->find({NodeKind::Thread, "fork-child"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(!roots.empty() && roots.front() == fork &&
                canonicalIds(
                    read->related(parent, RelationKind::ForkChildThread)) ==
                    std::vector<std::string>{"fork-child"},
            "forkedFromId keeps a fork relation while the fork remains a "
            "visible root");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("agent-child")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("structural-parent")},
           {"turnId", Value("agent-turn")},
           {"item",
            Value(Value::Object{{"id", Value("spawn-item")},
                                {"type", Value("subAgentActivity")},
                                {"agentThreadId", Value("agent-child")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef parent = read->find({NodeKind::Thread, "structural-parent"});
    const NodeRef item =
        findItem(*read, "structural-parent", "agent-turn", "spawn-item");
    const NodeRef child = read->find({NodeKind::Thread, "agent-child"});
    const auto roots =
        canonicalIds(read->related(runtime, RelationKind::RootThread));
    require(std::find(roots.begin(), roots.end(), "agent-child") == roots.end(),
            "an agent-owned child is removed from canonical root order");
    require(parent && item && child &&
                read->related(parent, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{child} &&
                read->related(item, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{child} &&
                read->related(child, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{parent},
            "agent activity relates both its owner thread and source item to "
            "the stable child thread");
  }
}

void agentChildAggregatesTrackEveryReferencingItem() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  for (const std::string_view id :
       {"shared-agent-child", "replacement-agent-child"}) {
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
         Value::Object{{"thread", Value(Value::Object{{"id", Value(id)}})}}}));
  }

  const auto agentItem = [](std::string id, std::string childId) {
    return Value(Value::Object{{"id", Value(std::move(id))},
                               {"type", Value("subAgentActivity")},
                               {"agentThreadId", Value(std::move(childId))}});
  };
  Value::Object owner{
      {"id", Value("agent-owner")},
      {"turns",
       Value(Value::Array{Value(Value::Object{
           {"id", Value("agent-owner-turn")},
           {"items",
            Value(Value::Array{
                agentItem("first-agent-item", "shared-agent-child"),
                agentItem("second-agent-item", "shared-agent-child")})}})})}};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{{"thread", Value(std::move(owner))}}}));

  NodeRef firstItem;
  NodeRef secondItem;
  NodeRef sharedChild;
  NodeRef replacementChild;
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef ownerThread = read->find({NodeKind::Thread, "agent-owner"});
    firstItem =
        findItem(*read, "agent-owner", "agent-owner-turn", "first-agent-item");
    secondItem =
        findItem(*read, "agent-owner", "agent-owner-turn", "second-agent-item");
    sharedChild = read->find({NodeKind::Thread, "shared-agent-child"});
    replacementChild =
        read->find({NodeKind::Thread, "replacement-agent-child"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(ownerThread && firstItem && secondItem && sharedChild &&
                replacementChild &&
                read->related(firstItem, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{sharedChild} &&
                read->related(secondItem, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{sharedChild} &&
                read->related(ownerThread, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{sharedChild} &&
                read->related(sharedChild, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{ownerThread} &&
                std::ranges::find(roots, sharedChild) == roots.end(),
            "multiple items share one owner-level agent-child relation");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{{"threadId", Value("agent-owner")},
                     {"turnId", Value("agent-owner-turn")},
                     {"item", agentItem("first-agent-item",
                                        "replacement-agent-child")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef ownerThread = read->find({NodeKind::Thread, "agent-owner"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(ownerThread && firstItem && secondItem && sharedChild &&
                replacementChild &&
                read->related(firstItem, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{replacementChild} &&
                read->related(secondItem, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{sharedChild} &&
                read->related(ownerThread, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{replacementChild, sharedChild} &&
                read->related(sharedChild, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{ownerThread} &&
                read->related(replacementChild, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{ownerThread} &&
                std::ranges::find(roots, sharedChild) == roots.end() &&
                std::ranges::find(roots, replacementChild) == roots.end(),
            "reassigning one of multiple items preserves the aggregate edge "
            "still referenced by its sibling item");
  }

  const ProtocolRequestId firstReadId("agent-owner-first-read");
  const ApplyResult firstRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", firstReadId,
       Value::Object{{"threadId", Value("agent-owner")}}});
  Value::Object retainedOwner{
      {"id", Value("agent-owner")},
      {"turns",
       Value(Value::Array{Value(Value::Object{
           {"id", Value("agent-owner-turn")},
           {"items", Value(Value::Array{agentItem(
                         "second-agent-item", "shared-agent-child")})}})})}};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", firstReadId,
       Value::Object{{"thread", Value(std::move(retainedOwner))}},
       firstRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef ownerThread = read->find({NodeKind::Thread, "agent-owner"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(firstItem && !read->live(firstItem) &&
                !read->find(firstItem->id()) && ownerThread && secondItem &&
                read->find(secondItem->id()) == secondItem && sharedChild &&
                replacementChild &&
                read->related(ownerThread, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{sharedChild} &&
                read->related(sharedChild, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{ownerThread} &&
                read->related(replacementChild, RelationKind::ThreadOwner)
                    .empty() &&
                std::ranges::find(roots, sharedChild) == roots.end() &&
                std::ranges::find(roots, replacementChild) != roots.end(),
            "removing one referencing item keeps the shared owner aggregate "
            "and releases only its unreferenced child");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{{"threadId", Value("agent-owner")},
                     {"turnId", Value("agent-owner-turn")},
                     {"item", agentItem("second-agent-item",
                                        "replacement-agent-child")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef ownerThread = read->find({NodeKind::Thread, "agent-owner"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(ownerThread && secondItem && sharedChild && replacementChild &&
                read->related(secondItem, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{replacementChild} &&
                read->related(ownerThread, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{replacementChild} &&
                read->related(sharedChild, RelationKind::ThreadOwner).empty() &&
                read->related(replacementChild, RelationKind::ThreadOwner) ==
                    std::vector<NodeRef>{ownerThread} &&
                std::ranges::find(roots, sharedChild) != roots.end() &&
                std::ranges::find(roots, replacementChild) == roots.end(),
            "reassigning the final referencing item replaces only its exact "
            "owner aggregate and promotes the released child");
  }

  const ProtocolRequestId emptyReadId("agent-owner-empty-read");
  const ApplyResult emptyRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", emptyReadId,
       Value::Object{{"threadId", Value("agent-owner")}}});
  Value::Object emptyOwner{{"id", Value("agent-owner")},
                           {"turns", Value(Value::Array{Value(Value::Object{
                                         {"id", Value("agent-owner-turn")},
                                         {"items", Value(Value::Array{})}})})}};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", emptyReadId,
       Value::Object{{"thread", Value(std::move(emptyOwner))}},
       emptyRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef ownerThread = read->find({NodeKind::Thread, "agent-owner"});
    const auto roots = read->related(runtime, RelationKind::RootThread);
    require(secondItem && !read->live(secondItem) &&
                !read->find(secondItem->id()) && ownerThread &&
                replacementChild &&
                read->related(ownerThread, RelationKind::AgentChildThread)
                    .empty() &&
                read->related(replacementChild, RelationKind::ThreadOwner)
                    .empty() &&
                std::ranges::find(roots, replacementChild) != roots.end(),
            "removing the final referencing item clears the aggregate and "
            "promotes its released child");
  }
}

void inspectorIndexFollowsProtocolIngestionOrder() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  for (const std::string_view threadId : {"indexed-provider-owner",
                                          "indexed-provider-child"})
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
         Value::Object{{"thread", Value(Value::Object{
                                      {"id", Value(threadId)}})}}}));
  const auto ingest = [&](std::string itemId, std::string type,
                          Value::Object fields, std::string threadId,
                          std::string turnId) {
    fields.emplace("id", Value(std::move(itemId)));
    fields.emplace("type", Value(std::move(type)));
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
         Value::Object{{"threadId", Value(std::move(threadId))},
                       {"turnId", Value(std::move(turnId))},
                       {"item", Value(std::move(fields))}}}));
  };
  ingest("indexed-provider-start", "subAgentActivity",
         {{"kind", Value("started")},
          {"agentThreadId", Value("indexed-provider-child")},
          {"prompt", Value("started")}},
         "indexed-provider-owner", "indexed-provider-turn");

  NodeRef owner;
  const InspectorAgentSelector *selectorStorage = nullptr;
  std::uint64_t orderRevision = 0;
  {
    auto read = graph.tryRead();
    owner = read->find({NodeKind::Thread, "indexed-provider-owner"});
    const InspectorThreadIndex *index = read->inspectorIndex(owner);
    require(index && index->agents.size() == 1,
            "provider-ingested Agent item reaches the Inspector index when "
            "parenting precedes type merge");
    if (index && index->agents.size() == 1) {
      selectorStorage = &index->agents.front();
      orderRevision = index->agentOrderRevision;
    }
  }

  ingest("indexed-provider-progress", "subAgentActivity",
         {{"kind", Value("progress")},
          {"agentThreadId", Value("indexed-provider-child")},
          {"prompt", Value("progress")}},
         "indexed-provider-owner", "indexed-provider-turn");
  ingest("indexed-provider-plan", "plan", {{"text", Value("provider plan")}},
         "indexed-provider-owner", "indexed-provider-turn");
  ingest("indexed-provider-message", "agentMessage",
         {{"text", Value("provider result")}}, "indexed-provider-child",
         "indexed-provider-child-turn");

  auto read = graph.tryRead();
  const InspectorThreadIndex *ownerIndex = read->inspectorIndex(owner);
  const NodeRef child =
      read->find({NodeKind::Thread, "indexed-provider-child"});
  const InspectorThreadIndex *childIndex = read->inspectorIndex(child);
  const NodeRef plan = findItem(*read, "indexed-provider-owner",
                                "indexed-provider-turn",
                                "indexed-provider-plan");
  const NodeRef message = findItem(*read, "indexed-provider-child",
                                   "indexed-provider-child-turn",
                                   "indexed-provider-message");
  require(ownerIndex && ownerIndex->agents.size() == 1 &&
              &ownerIndex->agents.front() == selectorStorage &&
              ownerIndex->agents.front().contributors.size() == 2 &&
              candidateSource(ownerIndex->agents.front(), 4) ==
                  ownerIndex->agents.front().contributors.back() &&
              ownerIndex->agentOrderRevision == orderRevision &&
              ownerIndex->planSource == plan && childIndex &&
              childIndex->latestAgentMessage() == message,
          "provider tail ingestion patches exact selectors while late-typed "
          "Plan and agentMessage items remain indexed");
}

void metadataOnlyReadsAndSparseListsPreserveThreadState() {
    NodeGraph graph;
    ProtocolUpdater updater(graph);
    Value::Object thread{{"id", "metadata-fork"},
                         {"forkedFromId", "metadata-origin"},
                         {"parentThreadId", "metadata-parent"},
                         {"turns", Value::Array{Value::Object{{"id", "retained-turn"}}}}};
    DecodedMessage initial{DecodedMessageKind::ClientResult, "thread/read", {}, {{"thread", thread}}};
    static_cast<void>(applyCorrelatedResult(updater, initial, {{"threadId", "metadata-fork"}, {"includeTurns", true}}));
    Value::Object listed{{"id", "metadata-fork"}, {"forkedFromId", nullptr}, {"parentThreadId", nullptr}};
    DecodedMessage listing{DecodedMessageKind::ClientResult, "thread/list", {}, {{"data", Value::Array{listed}}}};
    static_cast<void>(applyCorrelatedResult(updater, listing));
    {
        auto read = graph.tryRead();
        const auto fork = read->find({NodeKind::Thread, "metadata-fork"});
        require(read->related(read->find({NodeKind::Thread, "metadata-origin"}), RelationKind::ForkChildThread) ==
                        std::vector<NodeRef>{fork} &&
                    read->related(read->find({NodeKind::Thread, "metadata-parent"}), RelationKind::StructuralChildThread) ==
                        std::vector<NodeRef>{fork},
                "a sparse list preserves lineage before any later metadata read");
    }
    thread["turns"] = Value::Array{};
    DecodedMessage metadata{DecodedMessageKind::ClientResult, "thread/read", {}, {{"thread", thread}}};
    static_cast<void>(applyCorrelatedResult(updater, metadata, {{"threadId", "metadata-fork"}, {"includeTurns", false}}));
    auto read = graph.tryRead();
    const auto fork = read->find({NodeKind::Thread, "metadata-fork"});
    const auto origin = read->find({NodeKind::Thread, "metadata-origin"});
    const auto parent = read->find({NodeKind::Thread, "metadata-parent"});
    require(fork && read->children(fork).size() == 1 &&
                read->children(fork).front()->id() == scopedTurnNodeId("metadata-fork", "retained-turn"),
            "metadata-only reads preserve cached turn history even when the response contains an empty turns array");
    require(read->related(origin, RelationKind::ForkChildThread) == std::vector<NodeRef>{fork} &&
                read->related(parent, RelationKind::StructuralChildThread) == std::vector<NodeRef>{fork},
            "sparse list nulls cannot clear authoritative fork or structural lineage");
}

void forkRelationsFollowTheCurrentSource() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  for (const std::string_view id : {"fork-source-a", "fork-source-b"}) {
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
         Value::Object{{"thread", Value(Value::Object{{"id", Value(id)}})}}}));
  }
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/fork",
       ProtocolRequestId("initial-fork"),
       Value::Object{
           {"thread",
            Value(Value::Object{{"id", Value("changing-fork")},
                                {"forkedFromId", Value("fork-source-a")}})}}}));

  NodeRef fork;
  {
    auto read = graph.tryRead();
    const NodeRef sourceA = read->find({NodeKind::Thread, "fork-source-a"});
    fork = read->find({NodeKind::Thread, "changing-fork"});
    require(sourceA && fork &&
                read->related(sourceA, RelationKind::ForkChildThread) ==
                    std::vector<NodeRef>{fork},
            "a fork starts with one source-to-child relation");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread",
            Value(Value::Object{{"id", Value("changing-fork")},
                                {"forkedFromId", Value("fork-source-b")}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef sourceA = read->find({NodeKind::Thread, "fork-source-a"});
    const NodeRef sourceB = read->find({NodeKind::Thread, "fork-source-b"});
    require(read->find({NodeKind::Thread, "changing-fork"}) == fork &&
                read->related(sourceA, RelationKind::ForkChildThread).empty() &&
                read->related(sourceB, RelationKind::ForkChildThread) ==
                    std::vector<NodeRef>{fork},
            "fork reassignment removes the old source-to-child direction "
            "before adding the new source");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{{"thread", Value(Value::Object{
                                    {"id", Value("changing-fork")},
                                    {"forkedFromId", Value(nullptr)}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef sourceA = read->find({NodeKind::Thread, "fork-source-a"});
    const NodeRef sourceB = read->find({NodeKind::Thread, "fork-source-b"});
    require(read->find({NodeKind::Thread, "changing-fork"}) == fork &&
                read->related(sourceA, RelationKind::ForkChildThread).empty() &&
                read->related(sourceB, RelationKind::ForkChildThread).empty(),
            "clearing forkedFromId removes the prior source relation while "
            "preserving the fork NodeRef");
  }
}

void semanticDeltasAndHydratedOrderStayCurrent() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  const auto delta = [&](std::string method, std::string itemId,
                         std::string text, std::string indexName = {},
                         std::uint64_t index = 0) {
    Value::Object payload{{"threadId", Value("semantic-thread")},
                          {"turnId", Value("semantic-turn")},
                          {"itemId", Value(std::move(itemId))},
                          {"delta", Value(std::move(text))}};
    if (!indexName.empty())
      payload.emplace(std::move(indexName), Value(index));
    static_cast<void>(
        updater.apply({DecodedMessageKind::ServerNotification,
                       std::move(method), std::nullopt, std::move(payload)}));
  };
  delta("item/plan/delta", "plan-item", "step one");
  delta("item/reasoning/summaryTextDelta", "reasoning-item", "second",
        "summaryIndex", 1);
  delta("item/reasoning/summaryTextDelta", "reasoning-item", " part",
        "summaryIndex", 1);
  delta("item/reasoning/textDelta", "reasoning-item", "details", "contentIndex",
        0);
  delta("item/commandExecution/outputDelta", "command-item", "line one\n");

  {
    auto read = graph.tryRead();
    const auto plan = read->state(
        findItem(*read, "semantic-thread", "semantic-turn", "plan-item"));
    const auto reasoning = read->state(
        findItem(*read, "semantic-thread", "semantic-turn", "reasoning-item"));
    const auto command = read->state(
        findItem(*read, "semantic-thread", "semantic-turn", "command-item"));
    const Value *text = field(plan, "text");
    const Value *summary = field(reasoning, "summary");
    const Value *content = field(reasoning, "content");
    const Value *output = field(command, "aggregatedOutput");
    require(
        text && text->asString() && *text->asString() == "step one" &&
            summary && summary->asArray() && summary->asArray()->size() == 2 &&
            summary->asArray()->at(1).asString() &&
            *summary->asArray()->at(1).asString() == "second part" && content &&
            content->asArray() && content->asArray()->front().asString() &&
            *content->asArray()->front().asString() == "details" && output &&
            output->asString() && *output->asString() == "line one\n",
        "all item deltas append to their concrete semantic fields");
  }

  Value::Object hydrated{
      {"id", Value("semantic-thread")},
      {"turns",
       Value(Value::Array{
           Value(Value::Object{
               {"id", Value("turn-two")},
               {"items",
                Value(Value::Array{
                    Value(Value::Object{{"id", Value("item-two")}}),
                    Value(Value::Object{{"id", Value("item-one")}})})}}),
           Value(Value::Object{
               {"id", Value("turn-one")},
               {"items", Value(Value::Array{Value(Value::Object{
                             {"id", Value("item-three")}})})}})})}};
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "thread/read",
                ProtocolRequestId("hydrate-order"),
                Value::Object{{"thread", Value(std::move(hydrated))}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "semantic-thread"});
    const NodeRef turnTwo = findTurn(*read, "semantic-thread", "turn-two");
    require(protocolIds(*read, read->children(thread)) ==
                    std::vector<std::string>{"turn-two", "turn-one"} &&
                protocolIds(*read, read->children(turnTwo)) ==
                    std::vector<std::string>{"item-two", "item-one"},
            "thread/read publishes exact turn and item order in one revision");
  }
}

void realtimeNotificationsMaintainOneCurrentSession() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto notify = [&](std::string method, Value::Object payload) {
    return updater.apply({DecodedMessageKind::ServerNotification,
                          std::move(method), std::nullopt, std::move(payload)});
  };

  static_cast<void>(
      notify("thread/realtime/started",
             Value::Object{{"threadId", Value("realtime-thread")},
                           {"realtimeSessionId", Value("session-one")},
                           {"version", Value("v1")}}));
  static_cast<void>(notify(
      "thread/realtime/itemAdded",
      Value::Object{{"threadId", Value("realtime-thread")},
                    {"item", Value(Value::Object{
                                 {"id", Value("raw-item")},
                                 {"type", Value("transcriptSegment")},
                                 {"text", Value("already committed")}})}}));
  static_cast<void>(notify(
      "thread/realtime/item/started",
      Value::Object{{"threadId", Value("realtime-thread")},
                    {"item", Value(Value::Object{
                                 {"id", Value("stream-item")},
                                 {"realtimeSessionId", Value("session-one")},
                                 {"type", Value("transcriptSegment")}})}}));
  for (const std::string_view delta : {"hello ", "world"}) {
    static_cast<void>(
        notify("thread/realtime/item/transcript/delta",
               Value::Object{{"threadId", Value("realtime-thread")},
                             {"itemId", Value("stream-item")},
                             {"delta", Value(delta)}}));
  }
  static_cast<void>(notify("thread/realtime/transcript/delta",
                           Value::Object{{"threadId", Value("realtime-thread")},
                                         {"role", Value("assistant")},
                                         {"delta", Value("draft")}}));
  static_cast<void>(notify("thread/realtime/transcript/delta",
                           Value::Object{{"threadId", Value("realtime-thread")},
                                         {"role", Value("user")},
                                         {"delta", Value("question")}}));
  static_cast<void>(notify("thread/realtime/transcript/done",
                           Value::Object{{"threadId", Value("realtime-thread")},
                                         {"role", Value("assistant")},
                                         {"text", Value("final answer")}}));
  for (const std::string_view data : {"YXVkaW8x", "YXVkaW8y"}) {
    static_cast<void>(notify(
        "thread/realtime/outputAudio/delta",
        Value::Object{
            {"threadId", Value("realtime-thread")},
            {"audio", Value(Value::Object{{"itemId", Value("stream-item")},
                                          {"data", Value(data)},
                                          {"sampleRate", Value(24000)}})}}));
  }
  static_cast<void>(notify("thread/realtime/sdp",
                           Value::Object{{"threadId", Value("realtime-thread")},
                                         {"sdp", Value("current-sdp")}}));
  for (const std::string_view error : {"first error", "second error"}) {
    static_cast<void>(
        notify("thread/realtime/error",
               Value::Object{{"threadId", Value("realtime-thread")},
                             {"message", Value(error)}}));
  }
  static_cast<void>(
      notify("thread/realtime/item/completed",
             Value::Object{
                 {"threadId", Value("realtime-thread")},
                 {"item", Value(Value::Object{
                              {"id", Value("stream-item")},
                              {"realtimeSessionId", Value("session-one")},
                              {"text", Value("authoritative transcript")}})}}));
  static_cast<void>(notify(
      "thread/realtime/item/started",
      Value::Object{{"threadId", Value("realtime-thread")},
                    {"item", Value(Value::Object{
                                 {"id", Value("future-item")},
                                 {"realtimeSessionId", Value("session-one")},
                                 {"status", Value("futureProviderState")}})}}));
  static_cast<void>(notify(
      "thread/realtime/item/completed",
      Value::Object{{"threadId", Value("realtime-thread")},
                    {"item", Value(Value::Object{
                                 {"id", Value("future-item")},
                                 {"realtimeSessionId", Value("session-one")},
                                 {"status", Value("futureProviderState")}})}}));
  static_cast<void>(notify("thread/realtime/closed",
                           Value::Object{{"threadId", Value("realtime-thread")},
                                         {"reason", Value("remote close")}}));

  NodeRef session;
  NodeRef streamItem;
  NodeRef rawItem;
  NodeRef futureItem;
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "realtime-thread"});
    for (const NodeRef &child : read->children(thread)) {
      if (child->id().kind == NodeKind::RealtimeSession)
        session = child;
    }
    require(session && read->parent(session) == thread,
            "realtime started creates one session contained by its thread");
    for (const NodeRef &child : read->children(session)) {
      const std::string id = protocolCanonicalId(*read->state(child), child);
      if (id == "stream-item")
        streamItem = child;
      else if (id == "raw-item")
        rawItem = child;
      else if (id == "future-item")
        futureItem = child;
    }
    const auto sessionState = read->state(session);
    const auto itemState = read->state(streamItem);
    const auto futureState = read->state(futureItem);
    const Value *transcripts = field(sessionState, "transcripts");
    const Value *completion = field(sessionState, "transcriptCompleted");
    const Value *errors = field(sessionState, "errors");
    const Value *audio = field(itemState, "outputAudioChunks");
    require(
        rawItem && streamItem && itemState->status == NodeStatus::Completed &&
            field(itemState, "transcript") &&
            *field(itemState, "transcript")->asString() == "hello world" &&
            audio && audio->asArray() && audio->asArray()->size() == 2,
        "realtime items retain identity, transcript, audio, and completion");
    require(futureItem && futureState &&
                futureState->status == NodeStatus::Unknown &&
                field(futureState, "status") &&
                *field(futureState, "status")->asString() ==
                    "futureProviderState",
            "realtime lifecycle fallback preserves an explicit forward "
            "status in typed and raw state");
    require(
        transcripts && transcripts->asObject() &&
            transcripts->find("assistant") &&
            *transcripts->find("assistant")->asString() == "final answer" &&
            transcripts->find("user") &&
            *transcripts->find("user")->asString() == "question" &&
            completion && completion->find("assistant") &&
            *completion->find("assistant")->asBool(),
        "role transcripts finalize independently without overwriting peers");
    require(errors && errors->asArray() && errors->asArray()->size() == 2 &&
                field(sessionState, "sdp") &&
                *field(sessionState, "sdp")->asString() == "current-sdp" &&
                sessionState->status == NodeStatus::Failed &&
                field(sessionState, "active") &&
                !*field(sessionState, "active")->asBool(),
            "errors append and close preserves the session's failed status");
  }

  const ApplyResult restarted =
      notify("thread/realtime/started",
             Value::Object{{"threadId", Value("realtime-thread")},
                           {"realtimeSessionId", Value("session-two")},
                           {"version", Value("v2")}});
  {
    auto read = graph.tryRead();
    const auto state = read->state(session);
    require(read->children(session).empty() &&
                std::ranges::find(restarted.change.removed, streamItem) !=
                    restarted.change.removed.end() &&
                std::ranges::find(restarted.change.removed, rawItem) !=
                    restarted.change.removed.end(),
            "a new realtime incarnation removes old current-session items");
    require(state->status == NodeStatus::Running &&
                field(state, "realtimeSessionId") &&
                *field(state, "realtimeSessionId")->asString() ==
                    "session-two" &&
                !field(state, "errors") && !field(state, "transcripts"),
            "new realtime start atomically resets only the current session");
  }
}

void hookRunsKeepNestedIdentityAndCurrentOwnership() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto notify = [&](std::string method, Value::Object payload) {
    return updater.apply({DecodedMessageKind::ServerNotification,
                          std::move(method), std::nullopt, std::move(payload)});
  };

  const ApplyResult firstStarted = notify(
      "hook/started",
      Value::Object{
          {"threadId", Value("hook-thread")},
          {"turnId", Value("hook-turn")},
          {"run", Value(Value::Object{{"id", Value("hook-run-a")},
                                      {"eventName", Value("preToolUse")},
                                      {"handlerType", Value("command")},
                                      {"status", Value("running")},
                                      {"startedAt", Value(std::int64_t{100})},
                                      {"entries", Value(Value::Array{})}})}});
  const ApplyResult secondStarted = notify(
      "hook/started",
      Value::Object{{"threadId", Value("hook-thread")},
                    {"run", Value(Value::Object{
                                {"id", Value("hook-run-b")},
                                {"eventName", Value("postToolUse")},
                                {"handlerType", Value("mcpTool")},
                                {"status", Value("running")},
                                {"startedAt", Value(std::int64_t{110})}})}});

  NodeRef first;
  NodeRef second;
  std::uint64_t secondStartedRevision = 0;
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "hook-thread"});
    const NodeRef turn = findTurn(*read, "hook-thread", "hook-turn");
    first = read->find({NodeKind::Hook, "hook-run-a"});
    second = read->find({NodeKind::Hook, "hook-run-b"});
    const auto firstState = read->state(first);
    const auto secondState = read->state(second);
    secondStartedRevision = read->changedRevision(second);
    require(first && second && first != second && thread && turn &&
                read->parent(first) == turn && read->parent(turn) == thread &&
                read->parent(second) == thread,
            "nested run ids preserve concurrent hook nodes under their "
            "optional turn or thread owner");
    require(firstState->status == NodeStatus::Running &&
                secondState->status == NodeStatus::Running &&
                protocolCanonicalId(*firstState, first) == "hook-run-a" &&
                protocolCanonicalId(*secondState, second) == "hook-run-b" &&
                field(firstState, "eventName") &&
                *field(firstState, "eventName")->asString() == "preToolUse" &&
                field(firstState, "threadId") &&
                *field(firstState, "threadId")->asString() == "hook-thread" &&
                field(firstState, "turnId") &&
                *field(firstState, "turnId")->asString() == "hook-turn",
            "hook starts retain the current nested summary and protocol "
            "addressing fields");
    require(std::ranges::find(firstStarted.change.affected, first) !=
                    firstStarted.change.affected.end() &&
                std::ranges::find(secondStarted.change.affected, second) !=
                    secondStarted.change.affected.end(),
            "each hook start reports its independently affected run");
  }

  const ApplyResult firstCompleted = notify(
      "hook/completed",
      Value::Object{
          {"threadId", Value("hook-thread")},
          {"turnId", Value("hook-turn")},
          {"run",
           Value(Value::Object{
               {"id", Value("hook-run-a")},
               {"eventName", Value("preToolUse")},
               {"status", Value("completed")},
               {"completedAt", Value(std::int64_t{145})},
               {"durationMs", Value(std::int64_t{45})},
               {"statusMessage", Value("accepted")},
               {"entries", Value(Value::Array{Value(Value::Object{
                               {"kind", Value("context")},
                               {"text", Value("current output")}})})}})}});
  {
    auto read = graph.tryRead();
    const NodeRef currentFirst = read->find({NodeKind::Hook, "hook-run-a"});
    const NodeRef currentSecond = read->find({NodeKind::Hook, "hook-run-b"});
    const auto firstState = read->state(currentFirst);
    const auto secondState = read->state(currentSecond);
    const Value *entries = field(firstState, "entries");
    require(
        currentFirst == first && currentSecond == second &&
            firstState->status == NodeStatus::Completed &&
            field(firstState, "startedAt") &&
            *field(firstState, "startedAt")->asInt64() == 100 &&
            field(firstState, "completedAt") &&
            *field(firstState, "completedAt")->asInt64() == 145 &&
            field(firstState, "lastMethod") &&
            *field(firstState, "lastMethod")->asString() == "hook/completed" &&
            entries && entries->asArray() && entries->asArray()->size() == 1,
        "hook completion updates the same run with its latest fields "
        "while retaining still-current start facts");
    require(secondState->status == NodeStatus::Running &&
                read->changedRevision(second) == secondStartedRevision &&
                std::ranges::find(firstCompleted.change.affected, second) ==
                    firstCompleted.change.affected.end(),
            "completing one hook run does not conflate or rewrite a concurrent "
            "run");
  }

  static_cast<void>(notify(
      "hook/completed",
      Value::Object{{"threadId", Value("hook-thread")},
                    {"run", Value(Value::Object{
                                {"id", Value("hook-run-b")},
                                {"status", Value("blocked")},
                                {"statusMessage",
                                 Value("policy prevented execution")}})}}));
  static_cast<void>(notify(
      "hook/completed",
      Value::Object{{"threadId", Value("hook-thread")},
                    {"run", Value(Value::Object{
                                {"id", Value("hook-run-forward")},
                                {"status", Value("futureProviderState")}})}}));
  static_cast<void>(notify(
      "hook/completed",
      Value::Object{{"threadId", Value("hook-thread")},
                    {"run", Value(Value::Object{
                                {"id", Value("hook-run-c")},
                                {"completedAt", Value(std::int64_t{200})}})}}));
  {
    auto read = graph.tryRead();
    const NodeRef blocked = read->find({NodeKind::Hook, "hook-run-b"});
    const NodeRef completed = read->find({NodeKind::Hook, "hook-run-c"});
    const NodeRef forward = read->find({NodeKind::Hook, "hook-run-forward"});
    require(
        blocked == second &&
            read->state(blocked)->status == NodeStatus::Failed && completed &&
            read->state(completed)->status == NodeStatus::Completed &&
            field(read->state(completed), "status") &&
            *field(read->state(completed), "status")->asString() == "completed",
        "hook terminal status is normalized while the raw current status "
        "remains available on the node");
    require(forward && read->state(forward)->status == NodeStatus::Unknown &&
                field(read->state(forward), "status") &&
                *field(read->state(forward), "status")->asString() ==
                    "futureProviderState",
            "hook lifecycle fallback preserves an explicit forward status");
  }

  const std::uint64_t beforeInvalid = graph.publishedRevision();
  const ApplyResult invalid =
      notify("hook/started",
             Value::Object{
                 {"threadId", Value("hook-thread")},
                 {"run", Value(Value::Object{{"status", Value("running")}})}});
  {
    auto read = graph.tryRead();
    require(invalid.change.empty() && read->revision() == beforeInvalid &&
                !read->find({NodeKind::Hook, "hook/started"}),
            "a hook notification without nested run.id is explicitly "
            "state-neutral instead of collapsing unrelated runs");
  }
}

void graphRelationsInvalidationAndIncarnationsAreExplicit() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  {
    auto write = graph.write();
    NodeRef connection = write.upsert({NodeKind::Connection, "connection"});
    write.setField(connection, "connectionGeneration", Value(1));
    write.setField(connection, "providerGeneration", Value(7));
    static_cast<void>(write.finish());
  }

  const auto notify = [&](std::string method, Value::Object payload) {
    return updater.apply({DecodedMessageKind::ServerNotification,
                          std::move(method), std::nullopt, std::move(payload)});
  };
  static_cast<void>(notify("command/exec/outputDelta",
                           Value::Object{{"processId", Value("reused-process")},
                                         {"stream", Value("stdout")},
                                         {"deltaBase64", Value("Zmlyc3Q=")},
                                         {"capReached", Value(false)}}));
  static_cast<void>(notify(
      "fs/changed",
      Value::Object{{"watchId", Value("reused-watch")},
                    {"changedPaths", Value(Value::Array{Value("/first")})}}));
  {
    auto write = graph.write();
    NodeRef connection = write.find({NodeKind::Connection, "connection"});
    write.setField(connection, "connectionGeneration", Value(2));
    write.setField(connection, "providerGeneration", Value(1));
    static_cast<void>(write.finish());
  }
  static_cast<void>(notify("command/exec/outputDelta",
                           Value::Object{{"processId", Value("reused-process")},
                                         {"stream", Value("stdout")},
                                         {"deltaBase64", Value("c2Vjb25k")},
                                         {"capReached", Value(true)}}));
  static_cast<void>(notify(
      "fs/changed",
      Value::Object{{"watchId", Value("reused-watch")},
                    {"changedPaths", Value(Value::Array{Value("/second")})}}));
  {
    auto read = graph.tryRead();
    const NodeRef firstProcess =
        findProtocolNode(*read, NodeKind::Process, "reused-process", 1);
    const NodeRef secondProcess =
        findProtocolNode(*read, NodeKind::Process, "reused-process", 2);
    const NodeRef firstWatch =
        findProtocolNode(*read, NodeKind::FilesystemWatch, "reused-watch", 1);
    const NodeRef secondWatch =
        findProtocolNode(*read, NodeKind::FilesystemWatch, "reused-watch", 2);
    const NodeRef connection = read->find({NodeKind::Connection, "connection"});
    require(
        firstProcess && secondProcess && firstProcess != secondProcess &&
            firstWatch && secondWatch && firstWatch != secondWatch,
        "connection-scoped process and watch IDs cannot cross incarnations");
    require(
        field(read->state(firstProcess), "stdoutBase64") &&
            *field(read->state(firstProcess), "stdoutBase64")->asString() ==
                "Zmlyc3Q=" &&
            field(read->state(secondProcess), "stdoutBase64") &&
            *field(read->state(secondProcess), "stdoutBase64")->asString() ==
                "c2Vjb25k",
        "same raw process ID retains isolated output per incarnation");
    const auto owned = read->related(connection, RelationKind::ProcessOwner);
    require(std::ranges::find(owned, firstProcess) != owned.end() &&
                std::ranges::find(owned, secondProcess) != owned.end(),
            "the connection directly owns its scoped process nodes");
  }

  Value::Object collabItem{
      {"id", Value("collab-item")},
      {"type", Value("collabAgentToolCall")},
      {"agentThreadId", Value(std::uint64_t{8})},
      {"receiverThreadIds",
       Value(Value::Array{Value("receiver-a"), Value(std::uint64_t{7}),
                          Value(""), Value("receiver-b")})},
      {"agentsStates",
       Value(Value::Object{{"state-only", Value(Value::Object{
                                                   {"status", Value("running")}})}})}};
  Value::Object thread{
      {"id", Value("related-thread")},
      {"projectId", Value("project-a")},
      {"section", Value(Value::Object{{"id", Value("section-a")},
                                      {"name", Value("Section A")}})},
      {"turns", Value(Value::Array{Value(Value::Object{
                    {"id", Value("related-turn")},
                    {"items", Value(Value::Array{Value(collabItem)})}})})}};
  static_cast<void>(notify(
      "thread/started", Value::Object{{"thread", Value(std::move(thread))}}));
  {
    auto read = graph.tryRead();
    const NodeRef owner = read->find({NodeKind::Thread, "related-thread"});
    const NodeRef item =
        findItem(*read, "related-thread", "related-turn", "collab-item");
    const NodeRef project = read->find({NodeKind::Project, "project-a"});
    const NodeRef section = read->find({NodeKind::ThreadSection, "section-a"});
    const NodeRef receiverA = read->find({NodeKind::Thread, "receiver-a"});
    const NodeRef receiverB = read->find({NodeKind::Thread, "receiver-b"});
    const NodeRef stateOnly = read->find({NodeKind::Thread, "state-only"});
    require(read->related(owner, RelationKind::ProjectMembership) ==
                    std::vector<NodeRef>{project} &&
                read->related(owner, RelationKind::SectionMembership) ==
                    std::vector<NodeRef>{section},
            "thread descriptors populate direct project and section relations");
    require(read->related(item, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{receiverA, receiverB, stateOnly} &&
                read->related(owner, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{receiverA, receiverB, stateOnly},
            "all reported agent IDs populate stable child-thread relations");
  }

  static_cast<void>(notify(
      "item/completed",
      Value::Object{
          {"threadId", Value("related-thread")},
          {"turnId", Value("related-turn")},
          {"item",
           Value(Value::Object{{"id", Value("collab-item")},
                               {"type", Value("collabAgentToolCall")},
                               {"receiverThreadIds",
                                Value(Value::Array{Value("receiver-b")})},
                               {"agentsStates", Value(Value::Object{})}})}}));
  static_cast<void>(notify("thread/project/updated",
                           Value::Object{{"threadId", Value("related-thread")},
                                         {"projectId", Value("project-b")}}));
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/section/move", std::nullopt,
       Value::Object{{"threadId", Value("related-thread")},
                     {"sectionId", Value("section-b")}}}));
  static_cast<void>(notify(
      "thread/goal/updated",
      Value::Object{{"threadId", Value("related-thread")},
                    {"turnId", Value("related-turn")},
                    {"goal", Value(Value::Object{{"text", Value("ship")}})}}));
  static_cast<void>(
      notify("thread/goal/cleared",
             Value::Object{{"threadId", Value("related-thread")}}));
  static_cast<void>(
      notify("thread/queue/changed",
             Value::Object{{"threadId", Value("related-thread")}}));
  static_cast<void>(notify("skills/changed", Value::Object{}));
  static_cast<void>(notify("project/changed",
                           Value::Object{{"projectId", Value("project-b")},
                                         {"changeType", Value("updated")}}));
  {
    auto read = graph.tryRead();
    const NodeRef owner = read->find({NodeKind::Thread, "related-thread"});
    const NodeRef item =
        findItem(*read, "related-thread", "related-turn", "collab-item");
    const NodeRef receiverB = read->find({NodeKind::Thread, "receiver-b"});
    const NodeRef projectB = read->find({NodeKind::Project, "project-b"});
    const NodeRef sectionB = read->find({NodeKind::ThreadSection, "section-b"});
    const auto ownerState = read->state(owner);
    require(read->related(item, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{receiverB} &&
                read->related(owner, RelationKind::AgentChildThread) ==
                    std::vector<NodeRef>{receiverB},
            "authoritative receiver replacement removes stale child relations");
    require(read->related(owner, RelationKind::ProjectMembership) ==
                    std::vector<NodeRef>{projectB} &&
                read->related(owner, RelationKind::SectionMembership) ==
                    std::vector<NodeRef>{sectionB},
            "exact project and section assignments replace prior relations");
    require(field(ownerState, "goal") && field(ownerState, "goal")->isNull() &&
                field(ownerState, "goalTurnId") &&
                field(ownerState, "goalTurnId")->isNull() &&
                field(ownerState, "queueStale") &&
                *field(ownerState, "queueStale")->asBool(),
            "goal clearing is known-null and queue changes invalidate state");
    const auto skills = read->state(read->find({NodeKind::Catalog, "skills"}));
    require(field(skills, "stale") && *field(skills, "stale")->asBool() &&
                field(read->state(projectB), "stale") &&
                *field(read->state(projectB), "stale")->asBool(),
            "catalog and project invalidations are explicit current facts");
  }

  static_cast<void>(notify("thread/project/updated",
                           Value::Object{{"threadId", Value("related-thread")},
                                         {"projectId", Value(nullptr)}}));
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/section/move", std::nullopt,
       Value::Object{{"threadId", Value("related-thread")},
                     {"sectionId", Value(nullptr)}}}));
  {
    auto read = graph.tryRead();
    const NodeRef owner = read->find({NodeKind::Thread, "related-thread"});
    require(read->related(owner, RelationKind::ProjectMembership).empty() &&
                read->related(owner, RelationKind::SectionMembership).empty(),
            "nullable project and section updates remove stale membership");
  }
}

void promptMaterializationDoesNotAcknowledgeDelivery() {
  NodeGraph graph;
  NodeRef local;
  {
    auto write = graph.write();
    NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
    NodeRef thread = write.upsert({NodeKind::Thread, "prompt-thread"});
    NodeRef turn = write.upsert({NodeKind::Turn, "local-turn"});
    local = write.upsert({NodeKind::Item, "local-prompt"});
    write.setParent(thread, turn);
    write.setParent(turn, local);
    write.setField(local, "local", Value(true));
    write.setField(local, "clientUserMessageId", Value("client-prompt"));
    write.setField(local, "dispatchState", Value("awaitingResult"));
    write.setStatus(local, NodeStatus::Running);
    write.relate(turn, RelationKind::TurnRootItem, local);
    write.relate(runtime, RelationKind::PendingPrompt, local);
    static_cast<void>(write.finish());
  }

  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{{"threadId", Value("prompt-thread")},
                     {"turnId", Value("provider-turn")},
                     {"item", Value(Value::Object{
                                  {"id", Value("provider-item")},
                                  {"type", Value("userMessage")},
                                  {"clientId", Value("client-prompt")}})}}}));
  auto read = graph.tryRead();
  const NodeRef authoritative =
      findItem(*read, "prompt-thread", "provider-turn", "provider-item");
  const auto localState = read->state(local);
  require(read->related(authoritative, RelationKind::PromptMaterialization) ==
              std::vector<NodeRef>{local},
          "authoritative prompt identity is related to its local node");
  require(
      read->related(read->parent(authoritative), RelationKind::TurnRootItem) ==
              std::vector<NodeRef>{authoritative} &&
          read->related(read->parent(local), RelationKind::TurnRootItem) ==
              std::vector<NodeRef>{local},
      "inbound materialization roots the provider Turn without changing "
      "the still-unacknowledged optimistic Turn ownership");
  require(localState->status == NodeStatus::Running &&
              field(localState, "dispatchState") &&
              *field(localState, "dispatchState")->asString() ==
                  "awaitingResult",
          "inbound materialization alone never acknowledges outbound delivery");
}

void steeringMaterializationKeepsProviderOrderAndVisualIdentity() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  NodeRef local;
  NodeRef root;
  NodeRef intervening;
  {
    auto write = graph.write();
    NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
    NodeRef thread = write.upsert({NodeKind::Thread, "steering-thread"});
    NodeRef turn =
        write.upsert(scopedTurnNodeId("steering-thread", "steering-turn"));
    write.setField(turn, "protocolId", Value("steering-turn"));
    write.setField(turn, "protocolThreadId", Value("steering-thread"));
    root = write.upsert(scopedItemNodeId(turn->id(), "opening-prompt"));
    write.setField(root, "protocolId", Value("opening-prompt"));
    write.setField(root, "type", Value("userMessage"));
    local = write.upsert({NodeKind::Item, "local-steering"});
    write.setField(local, "type", Value("localPrompt"));
    write.setField(local, "local", Value(true));
    write.setField(local, "submissionId", Value(std::uint64_t{77}));
    write.setField(local, "clientUserMessageId", Value("steering-client"));
    write.setField(local, "startsTurn", Value(false));
    intervening =
        write.upsert(scopedItemNodeId(turn->id(), "intervening-activity"));
    write.setField(intervening, "protocolId", Value("intervening-activity"));
    write.setField(intervening, "type", Value("agentMessage"));
    write.setParent(thread, turn);
    write.setParent(turn, root);
    write.setParent(turn, local);
    write.setParent(turn, intervening);
    write.relate(turn, RelationKind::TurnRootItem, root);
    write.relate(runtime, RelationKind::PendingPrompt, local);
    static_cast<void>(write.finish());
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("steering-thread")},
           {"turnId", Value("steering-turn")},
           {"item", Value(Value::Object{{"id", Value("provider-steering")},
                                        {"type", Value("userMessage")},
                                        {"clientId", Value("steering-client")},
                                        {"text", Value("Steer here")}})}}}));

  auto read = graph.tryRead();
  const NodeRef turn = findTurn(*read, "steering-thread", "steering-turn");
  const NodeRef authoritative =
      findItem(*read, "steering-thread", "steering-turn", "provider-steering");
  const auto ordered = read->children(turn);
  const auto localPosition = std::ranges::find(ordered, local);
  const auto authoritativePosition = std::ranges::find(ordered, authoritative);
  const auto interveningPosition = std::ranges::find(ordered, intervening);
  const auto authoritativeState = read->state(authoritative);
  const Value *submission = field(authoritativeState, "localSubmissionId");
  require(authoritative && submission && submission->asUInt64() &&
              *submission->asUInt64() == 77 && localPosition != ordered.end() &&
              interveningPosition != ordered.end() &&
              authoritativePosition == std::next(interveningPosition),
          "a correlated steering item retains only its stable visual identity "
          "without changing provider arrival order");
  read.reset();

  Value::Array replacementItems{
      Value(Value::Object{{"id", Value("opening-prompt")},
                          {"type", Value("userMessage")}}),
      Value(Value::Object{{"id", Value("intervening-activity")},
                          {"type", Value("agentMessage")}}),
      Value(Value::Object{{"id", Value("replacement-activity")},
                          {"type", Value("agentMessage")}}),
      Value(Value::Object{{"id", Value("provider-steering")},
                          {"type", Value("userMessage")},
                          {"clientId", Value("steering-client")},
                          {"text", Value("Steer here")}})};
  Value::Object replacementTurn{{"id", Value("steering-turn")},
                                {"items", Value(std::move(replacementItems))}};
  Value::Object replacementThread{
      {"id", Value("steering-thread")},
      {"turns", Value(Value::Array{Value(std::move(replacementTurn))})}};
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/read",
       ProtocolRequestId("steering-replacement"),
       Value::Object{{"thread", Value(std::move(replacementThread))}}}));

  NodeRef replacementActivity;
  {
    read = graph.tryRead();
    const NodeRef replacementTurn =
        findTurn(*read, "steering-thread", "steering-turn");
    replacementActivity = findItem(*read, "steering-thread", "steering-turn",
                                   "replacement-activity");
    const auto replacementOrder = read->children(replacementTurn);
    require(replacementOrder ==
                std::vector<NodeRef>{root, intervening, replacementActivity,
                                     authoritative, local},
            "a full provider turn replacement did not retain provider order "
            "ahead of the private optimistic row");
  }
  read.reset();

  {
    auto write = graph.write();
    write.remove(local);
    static_cast<void>(write.finish());
  }
  Value::Array retiredReplacementItems{
      Value(Value::Object{{"id", Value("opening-prompt")},
                          {"type", Value("userMessage")}}),
      Value(Value::Object{{"id", Value("intervening-activity")},
                          {"type", Value("agentMessage")}}),
      Value(Value::Object{{"id", Value("replacement-activity")},
                          {"type", Value("agentMessage")}}),
      Value(Value::Object{{"id", Value("post-retirement-activity")},
                          {"type", Value("agentMessage")}}),
      Value(Value::Object{{"id", Value("provider-steering")},
                          {"type", Value("userMessage")},
                          {"text", Value("Steer here")}})};
  Value::Object retiredReplacementTurn{
      {"id", Value("steering-turn")},
      {"items", Value(std::move(retiredReplacementItems))}};
  Value::Object retiredReplacementThread{
      {"id", Value("steering-thread")},
      {"turns", Value(Value::Array{Value(std::move(retiredReplacementTurn))})}};
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/read",
       ProtocolRequestId("retired-steering-replacement"),
       Value::Object{{"thread", Value(std::move(retiredReplacementThread))}}}));
  {
    read = graph.tryRead();
    const NodeRef replacementTurn =
        findTurn(*read, "steering-thread", "steering-turn");
    const NodeRef postRetirement = findItem(
        *read, "steering-thread", "steering-turn", "post-retirement-activity");
    const auto replacementOrder = read->children(replacementTurn);
    const Value *retainedSubmission =
        field(read->state(authoritative), "localSubmissionId");
    require(replacementOrder ==
                std::vector<NodeRef>{root, intervening, replacementActivity,
                                     postRetirement, authoritative} &&
                retainedSubmission && retainedSubmission->asUInt64() &&
                *retainedSubmission->asUInt64() == 77,
            "retiring the local prompt changed provider order or discarded "
            "its stable presentation identity");
  }
}

void providerReplacementDerivesRootFromProviderOrder() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto readThread = [](std::string requestId,
                             std::array<std::string, 3> order) {
    Value::Array items;
    items.reserve(order.size());
    for (const std::string &id : order) {
      const std::string type =
          id == "activity" ? "agentMessage" : "userMessage";
      items.emplace_back(
          Value::Object{{"id", Value(id)}, {"type", Value(type)}});
    }
    return DecodedMessage{
        DecodedMessageKind::ClientResult, "thread/read",
        ProtocolRequestId(std::move(requestId)),
        Value::Object{
            {"thread",
             Value(Value::Object{
                 {"id", Value("stable-root-thread")},
                 {"turns", Value(Value::Array{Value(Value::Object{
                               {"id", Value("stable-root-turn")},
                               {"items", Value(std::move(items))}})})}})}}};
  };

  static_cast<void>(applyCorrelatedResult(
      updater,
      readThread("stable-root-initial", {"opening", "steering", "activity"})));
  NodeRef thread;
  NodeRef turn;
  NodeRef opening;
  NodeRef steering;
  NodeRef activity;
  {
    auto read = graph.tryRead();
    thread = read->find({NodeKind::Thread, "stable-root-thread"});
    turn = findTurn(*read, "stable-root-thread", "stable-root-turn");
    opening =
        findItem(*read, "stable-root-thread", "stable-root-turn", "opening");
    steering =
        findItem(*read, "stable-root-thread", "stable-root-turn", "steering");
    activity =
        findItem(*read, "stable-root-thread", "stable-root-turn", "activity");
    require(read->children(turn) ==
                    std::vector<NodeRef>{opening, steering, activity} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{opening},
            "the initial opening prompt was not the canonical Turn root");
  }

  const ApplyResult reordered = applyCorrelatedResult(
      updater,
      readThread("stable-root-reordered", {"steering", "opening", "activity"}));
  auto read = graph.tryRead();
  require(read->children(turn) ==
                  std::vector<NodeRef>{steering, opening, activity} &&
              read->related(turn, RelationKind::TurnRootItem) ==
                  std::vector<NodeRef>{steering},
          "prior local history overrode provider order or Turn ownership");
  require(
      read->live(opening) && read->live(steering) && read->live(activity) &&
          reordered.change.removed.size() == 1 &&
          reordered.change.removed.front()->id().kind == NodeKind::Operation,
      "a provider reorder retired live content");
}

void providerReplacementKeepsOnlyAnExplicitLocalRootFallback() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  NodeRef turn;
  NodeRef local;
  {
    auto write = graph.write();
    NodeRef thread =
        write.upsert({NodeKind::Thread, "local-root-snapshot"});
    turn = write.upsert(
        scopedTurnNodeId("local-root-snapshot", "local-root-turn"));
    write.setField(turn, "protocolId", Value("local-root-turn"));
    write.setField(turn, "protocolThreadId", Value("local-root-snapshot"));
    NodeState promptState;
    promptState.status = NodeStatus::Running;
    promptState.fields = {{"type", Value("localPrompt")},
                          {"local", Value(true)},
                          {"startsTurn", Value(true)}};
    local = write.upsert({NodeKind::Item, "local-root-prompt"},
                         std::move(promptState));
    write.setParent(thread, turn);
    write.setParent(turn, local);
    write.relate(turn, RelationKind::TurnRootItem, local);
    static_cast<void>(write.finish());
  }

  const auto snapshot = [](std::string requestId, Value::Array items) {
    return DecodedMessage{
        DecodedMessageKind::ClientResult, "thread/read",
        ProtocolRequestId(std::move(requestId)),
        Value::Object{{"thread",
                       Value(Value::Object{
                           {"id", Value("local-root-snapshot")},
                           {"turns", Value(Value::Array{Value(Value::Object{
                                         {"id", Value("local-root-turn")},
                                         {"items", Value(std::move(items))}})})}})}}};
  };
  static_cast<void>(
      applyCorrelatedResult(updater, snapshot("local-root-empty", {})));
  {
    auto read = graph.tryRead();
    require(read->children(turn) == std::vector<NodeRef>{local} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{local},
            "an empty provider snapshot cleared its explicit optimistic root");
  }

  Value::Array providerItems{Value(Value::Object{
      {"id", Value("provider-root")}, {"type", Value("userMessage")}})};
  static_cast<void>(applyCorrelatedResult(
      updater,
      snapshot("local-root-authoritative", std::move(providerItems))));
  auto read = graph.tryRead();
  const NodeRef authoritative = findItem(
      *read, "local-root-snapshot", "local-root-turn", "provider-root");
  require(read->children(turn) ==
                  std::vector<NodeRef>{authoritative, local} &&
              read->related(turn, RelationKind::TurnRootItem) ==
                  std::vector<NodeRef>{authoritative},
          "an optimistic root overrode the current provider root");
}

void turnRootsAndPagedHistoryStayExplicit() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  Value::Array completeItems;
  completeItems.emplace_back(Value::Object{{"id", Value("opening-prompt")},
                                           {"type", Value("userMessage")}});
  for (std::size_t index = 0; index < 82; ++index) {
    completeItems.emplace_back(
        Value::Object{{"id", Value("activity-" + std::to_string(index))},
                      {"type", Value("agentMessage")}});
  }
  completeItems.emplace_back(Value::Object{{"id", Value("later-steering")},
                                           {"type", Value("userMessage")}});
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "thread/read",
       ProtocolRequestId("complete-history"),
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("history-thread")},
                {"turns",
                 Value(Value::Array{Value(Value::Object{
                     {"id", Value("long-turn")},
                     {"items", Value(std::move(completeItems))}})})}})}}}));

  NodeRef openingPrompt;
  std::uint64_t threadRevision = 0;
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "history-thread"});
    const NodeRef turn = findTurn(*read, "history-thread", "long-turn");
    openingPrompt =
        findItem(*read, "history-thread", "long-turn", "opening-prompt");
    require(turn && openingPrompt &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{openingPrompt},
            "a turn directly relates to its authoritative opening prompt");
    threadRevision = read->changedRevision(thread);
  }
  const ApplyResult streamUpdate =
      updater.apply({DecodedMessageKind::ServerNotification,
                     "item/agentMessage/delta", std::nullopt,
                     Value::Object{{"threadId", Value("history-thread")},
                                   {"turnId", Value("long-turn")},
                                   {"itemId", Value("activity-81")},
                                   {"delta", Value("streamed")}}});
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "history-thread"});
    require(read->changedRevision(thread) > threadRevision &&
                std::ranges::find(streamUpdate.change.affected, thread) ==
                    streamUpdate.change.affected.end(),
            "an existing-item stream advances its aggregate correlation "
            "revision without scheduling a thread-row render");
  }

  Value::Array retainedSuffix{
      Value(Value::Object{{"id", Value("later-steering")},
                          {"type", Value("userMessage")}}),
      Value(Value::Object{{"id", Value("latest-activity")},
                          {"type", Value("agentMessage")}})};
  Value::Object suffixTurn{{"id", Value("long-turn")},
                           {"items", Value(std::move(retainedSuffix))}};
  Value::Object suffixThread{
      {"id", Value("history-thread")},
      {"turns", Value(Value::Array{Value(std::move(suffixTurn))})}};
  const ApplyResult suffixReplacement = applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "thread/read",
                ProtocolRequestId("suffix-history"),
                Value::Object{{"thread", Value(std::move(suffixThread))}}});
  NodeRef retainedTurn;
  NodeRef steering;
  NodeRef latest;
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "history-thread"});
    retainedTurn = findTurn(*read, "history-thread", "long-turn");
    steering = findItem(*read, "history-thread", "long-turn", "later-steering");
    latest = findItem(*read, "history-thread", "long-turn", "latest-activity");
    require(read->children(retainedTurn) ==
                    std::vector<NodeRef>{steering, latest} &&
                read->related(retainedTurn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{steering} &&
                !read->find(openingPrompt->id()) &&
                !read->live(openingPrompt) &&
                std::ranges::find(suffixReplacement.change.removed,
                                  openingPrompt) !=
                    suffixReplacement.change.removed.end(),
            "an authoritative suffix retires its omitted provider items and "
            "selects the first retained user message as the current root");
  }

  const ApplyResult removedHistory = updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
       Value::Object{{"threadId", Value("history-thread")}}});
  require(std::ranges::find(removedHistory.change.removed, retainedTurn) !=
                  removedHistory.change.removed.end() &&
              std::ranges::find(removedHistory.change.removed, steering) !=
                  removedHistory.change.removed.end() &&
              std::ranges::find(removedHistory.change.removed, latest) !=
                  removedHistory.change.removed.end(),
          "removing a hydrated thread retires all remaining current history");

  const ProtocolRequestId firstPage("turn-page-1");
  const ApplyResult firstPageRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/turns/list", firstPage,
       Value::Object{{"threadId", Value("paged-thread")}}});
  Value::Array firstTurns{Value(Value::Object{
      {"id", Value("newer-turn")},
      {"items", Value(Value::Array{
                    Value(Value::Object{{"id", Value("newer-root")},
                                        {"type", Value("userMessage")}}),
                    Value(Value::Object{{"id", Value("newer-final")},
                                        {"type", Value("agentMessage")}})})}})};
  const ApplyResult firstPageResult = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/turns/list", firstPage,
       Value::Object{{"data", Value(std::move(firstTurns))},
                     {"nextCursor", Value("older-page")}},
       firstPageRequest.primary});
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "paged-thread"});
    const NodeRef turn = findTurn(*read, "paged-thread", "newer-turn");
    const NodeRef root =
        findItem(*read, "paged-thread", "newer-turn", "newer-root");
    const NodeRef operation =
        read->find({NodeKind::Operation, firstPage.canonical()});
    const auto state = read->state(thread);
    const Value *hasMore = field(state, "historyHasMore");
    const Value *cursor = field(state, "historyNextCursor");
    require(thread && turn && root &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{root},
            "a turns page retains the opening item relation for each turn");
    require(!operation && firstPageRequest.primary &&
                std::ranges::find(firstPageResult.change.removed,
                                  firstPageRequest.primary) !=
                    firstPageResult.change.removed.end(),
            "a turns/list result uses its correlated request scope then "
            "retires the completed operation");
    require(hasMore && hasMore->asBool() && *hasMore->asBool() && cursor &&
                cursor->asString() && *cursor->asString() == "older-page",
            "a turns page exposes provider continuation on its thread");
  }

  const ProtocolRequestId newestItems("newest-items");
  const ApplyResult newestItemsRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/items/list", newestItems,
       Value::Object{{"threadId", Value("paged-thread")},
                     {"turnId", Value("newer-turn")},
                     {"sortDirection", Value("desc")}}});
  Value::Array newestPage{
      Value(Value::Object{
          {"turnId", Value("newer-turn")},
          {"item", Value(Value::Object{{"id", Value("newer-final")},
                                       {"type", Value("agentMessage")}})}}),
      Value(Value::Object{
          {"turnId", Value("newer-turn")},
          {"item",
           Value(Value::Object{{"id", Value("newer-command")},
                               {"type", Value("commandExecution")}})}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/items/list", newestItems,
       Value::Object{{"data", Value(std::move(newestPage))},
                     {"nextCursor", Value("older-items")}},
       newestItemsRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef turn = findTurn(*read, "paged-thread", "newer-turn");
    const NodeRef root =
        findItem(*read, "paged-thread", "newer-turn", "newer-root");
    require(protocolIds(*read, read->children(turn)) ==
                    std::vector<std::string>{"newer-root", "newer-command",
                                             "newer-final"} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{root},
            "a cursorless descending item page retains an omitted summary "
            "root before the newest window");
  }

  const ProtocolRequestId lastPage("turn-page-2");
  const ApplyResult lastPageRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/turns/list", lastPage,
       Value::Object{{"threadId", Value("paged-thread")},
                     {"cursor", Value("older-page")}}});
  Value::Array olderTurns{Value(Value::Object{
      {"id", Value("older-turn")},
      {"items",
       Value(Value::Array{Value(Value::Object{
           {"id", Value("older-root")}, {"type", Value("userMessage")}})})}})};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/turns/list", lastPage,
       Value::Object{{"data", Value(std::move(olderTurns))},
                     {"nextCursor", Value(nullptr)}},
       lastPageRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "paged-thread"});
    const auto state = read->state(thread);
    const Value *hasMore = field(state, "historyHasMore");
    require(protocolIds(*read, read->children(thread)) ==
                std::vector<std::string>{"older-turn", "newer-turn"} &&
                hasMore && hasMore->asBool() && !*hasMore->asBool() &&
                !field(state, "historyNextCursor"),
            "the final turns page clears provider continuation while "
            "retaining accumulated chronological history");
  }

   NodeGraph delayedGraph;
  ProtocolUpdater delayedUpdater(delayedGraph);
  const auto delayedTurn = [](std::string includedText) {
    return Value(Value::Object{
        {"id", Value("turn")},
        {"items", Value(Value::Array{
                      Value(Value::Object{{"id", Value("opening")},
                                          {"type", Value("userMessage")}}),
                      Value(Value::Object{
                          {"id", Value("included")},
                          {"type", Value("agentMessage")},
                          {"text", Value(std::move(includedText))}})})}});
  };
  Value::Object delayedThread{
      {"id", Value("delayed-page")},
      {"turns", Value(Value::Array{delayedTurn("initial")})}};
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{{"thread", Value(std::move(delayedThread))}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("delayed-page")},
           {"turnId", Value("turn")},
           {"startedAtMs", Value(std::uint64_t{10})},
           {"item", Value(Value::Object{{"id", Value("stale")},
                                        {"type", Value("agentMessage")},
                                        {"text", Value("pre-request")}})}}}));
  const ProtocolRequestId delayedPageId("delayed-turn-page");
  const ApplyResult delayedRequest = delayedUpdater.apply(
      {DecodedMessageKind::ClientRequest, "thread/turns/list", delayedPageId,
       Value::Object{{"threadId", Value("delayed-page")}}});
  const ApplyResult staleDelta =
      delayedUpdater.apply({DecodedMessageKind::ServerNotification,
                            "item/agentMessage/delta", std::nullopt,
                            Value::Object{{"threadId", Value("delayed-page")},
                                          {"turnId", Value("turn")},
                                          {"itemId", Value("stale")},
                                          {"delta", Value(" changed later")}}});
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/plan/delta", std::nullopt,
       Value::Object{{"threadId", Value("delayed-page")},
                     {"turnId", Value("turn")},
                     {"itemId", Value("placeholder")},
                     {"delta", Value("incomplete")}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("delayed-page")},
           {"turnId", Value("turn")},
           {"item", Value(Value::Object{{"id", Value("status-only")},
                                        {"type", Value("agentMessage")},
                                        {"status", Value("inProgress")}})}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("delayed-page")},
           {"turnId", Value("turn")},
           {"startedAtMs", Value("not-an-integer")},
           {"item", Value(Value::Object{{"id", Value("bad-timestamp")},
                                        {"type", Value("agentMessage")}})}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{{"threadId", Value("delayed-page")},
                     {"turnId", Value("turn")},
                     {"startedAtMs", Value(std::uint64_t{15})},
                     {"item", Value(Value::Object{
                                  {"id", Value("bad-type")},
                                  {"type", Value(std::uint64_t{7})}})}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("delayed-page")},
           {"turnId", Value("turn")},
           {"startedAtMs", Value(std::uint64_t{20})},
           {"item", Value(Value::Object{{"id", Value("started")},
                                        {"type", Value("agentMessage")},
                                        {"status", Value("futureStatus")},
                                        {"text", Value("active work")}})}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{{"threadId", Value("delayed-page")},
                     {"turnId", Value("turn")},
                     {"completedAtMs", Value(std::uint64_t{30})},
                     {"item", Value(Value::Object{
                                  {"id", Value("completed")},
                                  {"type", Value("userMessage")},
                                  {"text", Value("newer authority")}})}}}));
  static_cast<void>(delayedUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{{"threadId", Value("delayed-page")},
                     {"turnId", Value("turn")},
                     {"completedAtMs", Value(std::uint64_t{40})},
                     {"item", Value(Value::Object{
                                  {"id", Value("included")},
                                  {"type", Value("agentMessage")},
                                  {"text", Value("newer included")}})}}}));
  NodeRef stale;
  NodeRef placeholder;
  NodeRef statusOnly;
  NodeRef badTimestamp;
  NodeRef badType;
  NodeRef started;
  NodeRef completed;
  NodeRef included;
  {
    auto read = delayedGraph.tryRead();
    stale = findItem(*read, "delayed-page", "turn", "stale");
    placeholder = findItem(*read, "delayed-page", "turn", "placeholder");
    statusOnly = findItem(*read, "delayed-page", "turn", "status-only");
    badTimestamp = findItem(*read, "delayed-page", "turn", "bad-timestamp");
    badType = findItem(*read, "delayed-page", "turn", "bad-type");
    started = findItem(*read, "delayed-page", "turn", "started");
    completed = findItem(*read, "delayed-page", "turn", "completed");
    included = findItem(*read, "delayed-page", "turn", "included");
    require(stale && placeholder && statusOnly && badTimestamp && badType &&
                started && completed && included &&
                read->changedRevision(stale) == staleDelta.change.revision &&
                read->fieldChangedRevision(stale, "startedAtMs") <=
                    delayedRequest.change.revision &&
                read->fieldChangedRevision(started, "startedAtMs") >
                    delayedRequest.change.revision &&
                read->statusChangedRevision(statusOnly) >
                    delayedRequest.change.revision &&
                read->fieldChangedRevision(statusOnly, "startedAtMs") == 0 &&
                read->fieldChangedRevision(badTimestamp, "startedAtMs") >
                    delayedRequest.change.revision &&
                read->fieldChangedRevision(badType, "startedAtMs") >
                    delayedRequest.change.revision &&
                read->fieldChangedRevision(completed, "completedAtMs") >
                    delayedRequest.change.revision,
            "the delayed-page fixture distinguishes later deltas from newer "
            "provider lifecycle authority");
  }
  const ApplyResult delayedResult = delayedUpdater.apply(
      {DecodedMessageKind::ClientResult, "thread/turns/list", delayedPageId,
       Value::Object{
           {"data", Value(Value::Array{delayedTurn("stale snapshot")})}},
       delayedRequest.primary});
  {
    auto read = delayedGraph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "delayed-page"});
    const NodeRef turn = findTurn(*read, "delayed-page", "turn");
    const NodeRef opening = findItem(*read, "delayed-page", "turn", "opening");
    const Value *startedAt = field(read->state(started), "startedAtMs");
    const Value *completedAt = field(read->state(completed), "completedAtMs");
    require(thread && turn && opening && included && stale && placeholder &&
                statusOnly && badTimestamp && badType && started && completed &&
                read->find(started->id()) == started &&
                read->find(completed->id()) == completed &&
                !read->find(stale->id()) && !read->find(placeholder->id()) &&
                !read->find(statusOnly->id()) && !read->live(stale) &&
                !read->find(badTimestamp->id()) && !read->find(badType->id()) &&
                !read->live(placeholder) && !read->live(statusOnly) &&
                !read->live(badTimestamp) && !read->live(badType) &&
                read->children(turn) == std::vector<NodeRef>{opening, included,
                                                             started,
                                                             completed} &&
                read->related(turn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{opening} &&
                read->state(included)->status == NodeStatus::Completed &&
                read->state(started)->status == NodeStatus::Unknown &&
                read->state(completed)->status == NodeStatus::Completed &&
                startedAt && startedAt->asUInt64() &&
                *startedAt->asUInt64() == 20 && completedAt &&
                completedAt->asUInt64() && *completedAt->asUInt64() == 30 &&
                field(read->state(included), "text") &&
                *field(read->state(included), "text")->asString() ==
                    "newer included" &&
                std::ranges::find(delayedResult.change.removed, stale) !=
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, placeholder) !=
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, statusOnly) !=
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, badTimestamp) !=
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, badType) !=
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, started) ==
                    delayedResult.change.removed.end() &&
                std::ranges::find(delayedResult.change.removed, completed) ==
                    delayedResult.change.removed.end(),
            "a delayed turn page preserves only newer authoritative lifecycle "
            "items and included field updates");
  }
}

void resultsAndListsCorrelate() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const ProtocolRequestId requestId("list-1");

  ApplyResult request =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/list",
                     requestId, Value::Object{{"limit", Value(20)}}});
  NodeRef operation;
  {
    auto read = graph.tryRead();
    operation = read->find({NodeKind::Operation, requestId.canonical()});
    require(operation && read->state(operation)->status == NodeStatus::Pending,
            "client request creates a pending correlated operation node");
  }

  Value::Array threads{
      Value(Value::Object{{"id", Value("listed-1")}, {"name", Value("First")}}),
      Value(
          Value::Object{{"id", Value("listed-2")}, {"name", Value("Second")}})};
  ApplyResult result =
      updater.apply({DecodedMessageKind::ClientResult, "thread/list", requestId,
                     Value::Object{{"data", Value(std::move(threads))},
                                   {"nextCursor", Value("next")}},
                     operation});
  require(result.change.revision == request.change.revision + 1,
          "correlated result is one later atomic revision");
  require(result.primary == operation,
          "a correlated result reports the exact Operation it accepted");
  {
    auto read = graph.tryRead();
    require(!read->find({NodeKind::Operation, requestId.canonical()}) &&
                std::ranges::find(result.change.removed, operation) !=
                    result.change.removed.end(),
            "successful result applies current state then retires its pending "
            "operation");
    require(read->find({NodeKind::Thread, "listed-1"}) &&
                read->find({NodeKind::Thread, "listed-2"}),
            "thread list result materializes its current entities");
  }

  const ProtocolRequestId failedId(22);
  const ApplyResult failedRequest =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/read", failedId,
                     Value::Object{{"threadId", Value("missing")}}});
  const ApplyResult failedResult = updater.apply(
      {DecodedMessageKind::ClientError, "thread/read", failedId,
       Value::Object{{"code", Value(-32001)}, {"message", Value("overloaded")}},
       failedRequest.primary});
  {
    auto read = graph.tryRead();
    NodeRef failed = read->find({NodeKind::Operation, failedId.canonical()});
    require(!failed && failedRequest.primary &&
                failedResult.primary == failedRequest.primary &&
                std::ranges::find(failedResult.change.removed,
                                  failedRequest.primary) !=
                    failedResult.change.removed.end(),
            "failed result retires its pending operation instead of keeping "
            "terminal history");
  }
}

void lateResultsCannotRecreateDeletedTargets() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const ProtocolRequestId requestId("late-rename");

  const ApplyResult request = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/name/set", requestId,
       Value::Object{{"threadId", Value("deleted-target")},
                     {"name", Value("stale name")}}});
  require(static_cast<bool>(request.primary),
          "an addressed rename request exposes its pending operation");
  {
    auto read = graph.tryRead();
    const NodeRef target = read->find({NodeKind::Thread, "deleted-target"});
    require(target && read->related(target, RelationKind::PendingOperation) ==
                          std::vector<NodeRef>{request.primary},
            "an addressed rename records its original operation target");
  }

  const ApplyResult deleted = updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
       Value::Object{{"threadId", Value("deleted-target")}}});
  {
    auto read = graph.tryRead();
    require(!read->find({NodeKind::Thread, "deleted-target"}) &&
                !read->find(request.primary->id()) &&
                std::ranges::find(deleted.change.removed, request.primary) !=
                    deleted.change.removed.end(),
            "deleting the rename target retires its in-flight operation");
  }

  const ApplyResult late =
      updater.apply({DecodedMessageKind::ClientResult, "thread/name/set",
                     requestId, Value::Object{}, request.primary});
  {
    auto read = graph.tryRead();
    require(!read->find({NodeKind::Thread, "deleted-target"}) &&
                !read->find(request.primary->id()) && !late.primary &&
                late.change.empty(),
            "a late mutation result is inert after its target-owned operation "
            "was retired");
  }
}

void exactRequestTargetsOverridePayloadAddressingAndLifetime() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("exact-target")},
                                          {"name", Value("Original")}})}}}));

  NodeRef exactTarget;
  {
    auto read = graph.tryRead();
    exactTarget = read->find({NodeKind::Thread, "exact-target"});
  }
  const ProtocolRequestId requestId("exact-target-read");
  DecodedMessage request{
      DecodedMessageKind::ClientRequest, "thread/read", requestId,
      Value::Object{{"threadId", Value("exact-target")},
                    {"turnId", Value("payload-decoy-turn")},
                    {"itemId", Value("payload-decoy-item")}}};
  request.requestTarget = exactTarget;
  const ApplyResult admitted = updater.apply(std::move(request));
  {
    auto read = graph.tryRead();
    const NodeId decoyTurn =
        scopedTurnNodeId("exact-target", "payload-decoy-turn");
    require(admitted.primary && exactTarget &&
                read->related(exactTarget, RelationKind::PendingOperation) ==
                    std::vector<NodeRef>{admitted.primary} &&
                !read->find(decoyTurn) &&
                !read->find(scopedItemNodeId(decoyTurn, "payload-decoy-item")),
            "a client request retains its exact action NodeRef instead of "
            "reconstructing a more-specific target from payload fields");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
       Value::Object{{"threadId", Value("exact-target")}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("exact-target")},
                                          {"name", Value("Replacement")}})}}}));
  const ApplyResult late = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", requestId,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("exact-target")},
                                          {"name", Value("Late stale")},
                                          {"turns", Value(Value::Array{})}})}},
       admitted.primary, std::int64_t{999999}});
  {
    auto read = graph.tryRead();
    const NodeRef replacement = read->find({NodeKind::Thread, "exact-target"});
    const Value *name =
        replacement ? field(read->state(replacement), "name") : nullptr;
    require(replacement && replacement != exactTarget &&
                !read->live(exactTarget) && name && name->asString() &&
                *name->asString() == "Replacement" &&
                !read->find(admitted.primary->id()) && !late.primary &&
                !field(read->state(replacement), "localActivityAt") &&
                late.change.empty(),
            "removing an exact target prevents its late response from "
            "mutating a replacement node with the same canonical id");
  }
}

void accountFacetsConvergeAndRateLimitPatchesStaySparse() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  const ProtocolRequestId accountReadId("account-read");
  const ApplyResult accountRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "account/read", accountReadId, {}});
  const Value::Object fullAccount{
      {"account", Value(Value::Object{{"type", Value("chatgpt")},
                                      {"email", Value("person@example.com")},
                                      {"planType", Value("plus")}})},
      {"requiresOpenaiAuth", Value(false)}};
  static_cast<void>(
      updater.apply({DecodedMessageKind::ClientResult, "account/read",
                     accountReadId, fullAccount, accountRequest.primary}));

  NodeRef accountNode;
  {
    auto read = graph.tryRead();
    accountNode = read->find({NodeKind::Account, "account"});
    require(accountNode && !read->find({NodeKind::Account, "account/read"}),
            "account/read materializes the one current account facet");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "account/updated", std::nullopt,
       Value::Object{{"authMode", Value("chatgpt")},
                     {"planType", Value("team")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef current = read->find({NodeKind::Account, "account"});
    const auto state = current ? read->state(current) : nullptr;
    const Value *account = field(state, "account");
    const Value *email =
        objectField(account ? account->asObject() : nullptr, "email");
    const Value *requiresAuth = field(state, "requiresOpenaiAuth");
    const Value *authMode = field(state, "authMode");
    const Value *planType = field(state, "planType");
    require(current == accountNode &&
                !read->find({NodeKind::Account, "account/updated"}) && email &&
                email->asString() &&
                *email->asString() == "person@example.com" && requiresAuth &&
                requiresAuth->asBool() && !*requiresAuth->asBool() &&
                authMode && authMode->asString() &&
                *authMode->asString() == "chatgpt" && planType &&
                planType->asString() && *planType->asString() == "team",
            "account/updated sparsely augments the same account/read node");
  }

  const ProtocolRequestId rateReadId("rate-limits-read");
  const ApplyResult rateRequest =
      updater.apply({DecodedMessageKind::ClientRequest,
                     "account/rateLimits/read",
                     rateReadId,
                     {}});
  const Value::Object fullRateLimits{
      {"accountId", Value("account-1")},
      {"rateLimitUpsell",
       Value(Value::Object{{"message", Value("upgrade available")}})},
      {"rateLimitResetCredits",
       Value(Value::Object{{"availableCount", Value(2)}})},
      {"rateLimitsByLimitId",
       Value(Value::Object{
           {"secondary-limit",
            Value(Value::Object{{"limitName", Value("secondary")}})}})},
      {"rateLimits",
       Value(Value::Object{
           {"limitId", Value("old-limit")},
           {"limitName", Value("preserve")},
           {"planType", Value("plus")},
           {"primary", Value(Value::Object{{"usedPercent", Value(25)},
                                           {"resetsAt", Value(1000)},
                                           {"windowDurationMins", Value(300)},
                                           {"futurePrimary", Value("keep")}})},
           {"secondary", Value(Value::Object{{"usedPercent", Value(10)},
                                             {"resetsAt", Value(2000)}})},
           {"futureOld", Value(1)}})}};
  static_cast<void>(updater.apply({DecodedMessageKind::ClientResult,
                                   "account/rateLimits/read", rateReadId,
                                   fullRateLimits, rateRequest.primary}));

  NodeRef rateLimitsNode;
  {
    auto read = graph.tryRead();
    rateLimitsNode = read->find({NodeKind::Account, "rate-limits"});
    require(rateLimitsNode &&
                !read->find({NodeKind::Account, "account/rateLimits/read"}),
            "rate-limit reads materialize one current rate-limit facet");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "account/rateLimits/updated",
       std::nullopt,
       Value::Object{
           {"rateLimits",
            Value(Value::Object{
                {"limitId", Value("new-limit")},
                {"primary", Value(Value::Object{{"usedPercent", Value(40)}})},
                {"futureNew", Value(2)}})}}}));
  {
    auto read = graph.tryRead();
    const NodeRef current = read->find({NodeKind::Account, "rate-limits"});
    const auto state = current ? read->state(current) : nullptr;
    const Value *limitsValue = field(state, "rateLimits");
    const Value::Object *limits =
        limitsValue ? limitsValue->asObject() : nullptr;
    const Value *primaryValue = objectField(limits, "primary");
    const Value::Object *primary =
        primaryValue ? primaryValue->asObject() : nullptr;
    const Value *secondaryValue = objectField(limits, "secondary");
    const Value::Object *secondary =
        secondaryValue ? secondaryValue->asObject() : nullptr;
    const Value *limitId = objectField(limits, "limitId");
    const Value *limitName = objectField(limits, "limitName");
    const Value *planType = objectField(limits, "planType");
    const Value *usedPercent = objectField(primary, "usedPercent");
    const Value *resetsAt = objectField(primary, "resetsAt");
    const Value *duration = objectField(primary, "windowDurationMins");
    const Value *futurePrimary = objectField(primary, "futurePrimary");
    const Value *secondaryPercent = objectField(secondary, "usedPercent");
    require(
        current == rateLimitsNode &&
            !read->find({NodeKind::Account, "account/rateLimits/updated"}) &&
            limitId && limitId->asString() &&
            *limitId->asString() == "new-limit" && limitName &&
            limitName->asString() && *limitName->asString() == "preserve" &&
            planType && planType->asString() &&
            *planType->asString() == "plus" && usedPercent &&
            usedPercent->asInt64() && *usedPercent->asInt64() == 40 &&
            resetsAt && resetsAt->asInt64() && *resetsAt->asInt64() == 1000 &&
            duration && duration->asInt64() && *duration->asInt64() == 300 &&
            futurePrimary && futurePrimary->asString() &&
            *futurePrimary->asString() == "keep" && secondaryPercent &&
            secondaryPercent->asInt64() && *secondaryPercent->asInt64() == 10 &&
            objectField(limits, "futureOld") &&
            objectField(limits, "futureNew") &&
            field(state, "rateLimitUpsell") &&
            field(state, "rateLimitResetCredits") &&
            field(state, "rateLimitsByLimitId"),
        "a sparse rate-limit notification patches present nested fields "
        "without clearing full-read metadata");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "account/rateLimits/updated",
       std::nullopt,
       Value::Object{{"rateLimits",
                      Value(Value::Object{{"limitName", Value(nullptr)}})}}}));
  {
    auto read = graph.tryRead();
    const auto state = read->state(rateLimitsNode);
    const Value *limitsValue = field(state, "rateLimits");
    const Value::Object *limits =
        limitsValue ? limitsValue->asObject() : nullptr;
    const Value *limitName = objectField(limits, "limitName");
    const Value *primaryValue = objectField(limits, "primary");
    const Value::Object *primary =
        primaryValue ? primaryValue->asObject() : nullptr;
    const Value *usedPercent = objectField(primary, "usedPercent");
    require(limitName && limitName->isNull() && usedPercent &&
                usedPercent->asInt64() && *usedPercent->asInt64() == 40 &&
                field(state, "rateLimitResetCredits"),
            "an explicit null clears only its rate-limit field while omitted "
            "current fields remain intact");
  }

  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "account/usage/read",
                std::nullopt, Value::Object{{"usage", Value(7)}}}));
  static_cast<void>(applyCorrelatedResult(
      updater,
      {DecodedMessageKind::ClientResult, "account/workspaceMessages/read",
       std::nullopt, Value::Object{{"messages", Value(Value::Array{})}}}));
  {
    auto read = graph.tryRead();
    require(
        read->find({NodeKind::Account, "account"}) == accountNode &&
            read->find({NodeKind::Account, "rate-limits"}) == rateLimitsNode &&
            read->find({NodeKind::Account, "account/usage/read"}) &&
            read->find({NodeKind::Account, "account/workspaceMessages/read"}),
        "usage and workspace-message snapshots remain separate account "
        "facets");
  }

  const ProtocolRequestId logoutId("account-logout");
  const ApplyResult logoutRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "account/logout", logoutId, {}});
  static_cast<void>(updater.apply({DecodedMessageKind::ClientResult,
                                   "account/logout",
                                   logoutId,
                                   {},
                                   logoutRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef current = read->find({NodeKind::Account, "account"});
    const auto state = current ? read->state(current) : nullptr;
    require(
        current == accountNode &&
            !read->find({NodeKind::Account, "account/logout"}) &&
            field(state, "account") && field(state, "account")->isNull() &&
            field(state, "authMode") && field(state, "authMode")->isNull() &&
            field(state, "planType") && field(state, "planType")->isNull() &&
            field(state, "requiresOpenaiAuth") &&
            field(state, "requiresOpenaiAuth")->asBool() &&
            !*field(state, "requiresOpenaiAuth")->asBool() &&
            field(state, "lastMethod") &&
            field(state, "lastMethod")->asString() &&
            *field(state, "lastMethod")->asString() == "account/logout",
        "logout clears the canonical account facet while preserving the "
        "provider authentication requirement");
  }
}

void workspaceConfigReadsRejectOlderResults() {
    NodeGraph graph;
    ProtocolUpdater updater(graph);
    const auto first = updater.apply({DecodedMessageKind::ClientRequest, "config/read", ProtocolRequestId("first"), {{"cwd", "/a"}}});
    const auto second = updater.apply({DecodedMessageKind::ClientRequest, "config/read", ProtocolRequestId("second"), {{"cwd", "/b"}}});
    const Value::Object config{{"config", Value(Value::Object{{"model", "new-model"}})}};
    static_cast<void>(
        updater.apply({DecodedMessageKind::ClientResult, "config/read", ProtocolRequestId("second"), config, second.primary}));
    static_cast<void>(updater.apply({DecodedMessageKind::ClientResult, "config/read", ProtocolRequestId("first"), config, first.primary}));
    {
        auto read = graph.tryRead();
        const auto state = read->state(read->find({NodeKind::Configuration, "config/read:workspace"}));
        require(field(state, "cwd") && field(state, "cwd")->asString() && *field(state, "cwd")->asString() == "/b",
                "an older configuration response cannot replace the current workspace");
        require(state->status == NodeStatus::Completed, "latest workspace read completes");
    }
    const auto failed = updater.apply({DecodedMessageKind::ClientRequest, "config/read", ProtocolRequestId("failed"), {{"cwd", "/b"}}});
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ClientError, "config/read", ProtocolRequestId("failed"), {{"message", "unavailable"}}, failed.primary}));
    {
        auto read = graph.tryRead();
        const auto state = read->state(read->find({NodeKind::Configuration, "config/read:workspace"}));
        require(state->status == NodeStatus::Failed && !field(state, "config"), "failed refresh never exposes an older default");
    }
}

void successfulRefreshesRetireInvalidationsAndConfigWritesInvalidate() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  static_cast<void>(updater.apply({DecodedMessageKind::ServerNotification,
                                   "skills/changed",
                                   std::nullopt,
                                   {}}));
  static_cast<void>(updater.apply({DecodedMessageKind::ServerNotification,
                                   "app/list/updated",
                                   std::nullopt,
                                   {}}));
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "skills/list", std::nullopt,
                Value::Object{{"data", Value(Value::Array{Value("skill")})}}}));
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "app/list", std::nullopt,
                Value::Object{{"data", Value(Value::Array{Value("app")})}}}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "project/changed", std::nullopt,
       Value::Object{{"projectId", Value("project-refresh")}}}));
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "project/read", std::nullopt,
                Value::Object{{"project", Value(Value::Object{
                                              {"id", Value("project-refresh")},
                                              {"name", Value("Current")}})}}}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/queue/changed",
       std::nullopt, Value::Object{{"threadId", Value("refresh-thread")}}}));
  const ProtocolRequestId queueId("queue-refresh");
  const ApplyResult queueRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/queue/list", queueId,
       Value::Object{{"threadId", Value("refresh-thread")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/queue/list", queueId,
       Value::Object{{"data", Value(Value::Array{Value("queued")})}},
       queueRequest.primary}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/reverted", std::nullopt,
       Value::Object{{"threadId", Value("refresh-thread")}}}));
  const ProtocolRequestId readId("history-refresh");
  const ApplyResult readRequest =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/read", readId,
                     Value::Object{{"threadId", Value("refresh-thread")},
                                   {"includeTurns", Value(true)}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", readId,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("refresh-thread")},
                                          {"turns", Value(Value::Array{})}})}},
       readRequest.primary}));

  {
    auto read = graph.tryRead();
    const auto skills = read->state(read->find({NodeKind::Catalog, "skills"}));
    const auto apps = read->state(read->find({NodeKind::Catalog, "app"}));
    const auto project =
        read->state(read->find({NodeKind::Project, "project-refresh"}));
    const auto thread =
        read->state(read->find({NodeKind::Thread, "refresh-thread"}));
    require(!field(skills, "stale") && !field(skills, "invalidatedBy") &&
                !field(apps, "stale") && !field(apps, "invalidatedBy") &&
                !field(project, "stale") && !field(thread, "queueStale") &&
                !field(thread, "historyStale"),
            "successful snapshots retire their matching invalidation facts");
  }

  const Value::Object firstConfig{
      {"config", Value(Value::Object{{"model", Value("old-model")}})},
      {"origins", Value(Value::Object{})}};
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "config/read", std::nullopt,
                firstConfig}));
  NodeRef configuration;
  {
    auto read = graph.tryRead();
    configuration = read->find({NodeKind::Configuration, "config/read"});
  }

  const ProtocolRequestId writeId("config-write");
  const ApplyResult writeRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "config/value/write", writeId,
       Value::Object{{"keyPath", Value("model")},
                     {"value", Value("new-model")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "config/value/write", writeId,
       Value::Object{{"status", Value("ok")}, {"version", Value("2")}},
       writeRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef current =
        read->find({NodeKind::Configuration, "config/read"});
    const auto state = current ? read->state(current) : nullptr;
    require(current == configuration && field(state, "stale") &&
                field(state, "stale")->asBool() &&
                *field(state, "stale")->asBool() &&
                field(state, "invalidatedBy") &&
                field(state, "invalidatedBy")->asString() &&
                *field(state, "invalidatedBy")->asString() ==
                    "config/value/write" &&
                !read->find({NodeKind::Configuration, "config/value/write"}),
            "config writes invalidate the canonical effective snapshot");
  }

  const Value::Object refreshedConfig{
      {"config", Value(Value::Object{{"model", Value("new-model")}})},
      {"origins", Value(Value::Object{})}};
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "config/read", std::nullopt,
                refreshedConfig}));
  {
    auto read = graph.tryRead();
    const NodeRef current =
        read->find({NodeKind::Configuration, "config/read"});
    const auto state = current ? read->state(current) : nullptr;
    const Value *configValue = field(state, "config");
    const Value *model =
        objectField(configValue ? configValue->asObject() : nullptr, "model");
    require(current == configuration && !field(state, "stale") &&
                !field(state, "invalidatedBy") && model && model->asString() &&
                *model->asString() == "new-model",
            "a fresh config read replaces and validates the same singleton");
  }

  const ProtocolRequestId batchId("config-batch-write");
  const ApplyResult batchRequest =
      updater.apply({DecodedMessageKind::ClientRequest, "config/batchWrite",
                     batchId, Value::Object{{"edits", Value(Value::Array{})}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ClientResult, "config/batchWrite", batchId,
       Value::Object{{"status", Value("ok")}, {"version", Value("3")}},
       batchRequest.primary}));
  {
    auto read = graph.tryRead();
    const NodeRef current =
        read->find({NodeKind::Configuration, "config/read"});
    const auto state = current ? read->state(current) : nullptr;
    require(
        current == configuration && field(state, "stale") &&
            field(state, "stale")->asBool() &&
            *field(state, "stale")->asBool() && field(state, "invalidatedBy") &&
            field(state, "invalidatedBy")->asString() &&
            *field(state, "invalidatedBy")->asString() == "config/batchWrite" &&
            !read->find({NodeKind::Configuration, "config/batchWrite"}),
        "batch config writes invalidate that same effective snapshot");
  }
}

void catalogResultsMaterializeNaturalEntityKinds() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto result = [&](std::string method, Value::Object payload) {
    return applyCorrelatedResult(updater, {DecodedMessageKind::ClientResult,
                                           std::move(method), std::nullopt,
                                           std::move(payload)});
  };

  static_cast<void>(result(
      "model/list",
      {{"data", Value(Value::Array{
                    Value(Value::Object{{"id", Value("model-a")},
                                        {"displayName", Value("Model A")}}),
                    Value(Value::Object{{"id", Value("model-b")},
                                        {"displayName", Value("Model B")}})})},
       {"nextCursor", Value("models-next")}}));
  static_cast<void>(
      result("permissionProfile/list",
             {{"data", Value(Value::Array{Value(Value::Object{
                           {"id", Value("trusted")},
                           {"description", Value("Trusted profile")},
                           {"allowed", Value(true)}})})}}));
  static_cast<void>(
      result("skills/list",
             {{"data", Value(Value::Array{Value(Value::Object{
                           {"cwd", Value("/workspace")},
                           {"skills", Value(Value::Array{Value(Value::Object{
                                          {"name", Value("review")},
                                          {"path", Value("/workspace/review")},
                                          {"enabled", Value(true)}})})}})})}}));
  static_cast<void>(
      result("hooks/list",
             {{"data", Value(Value::Array{Value(Value::Object{
                           {"cwd", Value("/workspace")},
                           {"hooks", Value(Value::Array{Value(Value::Object{
                                         {"key", Value("after-turn")},
                                         {"eventName", Value("afterAgent")},
                                         {"enabled", Value(true)}})})}})})}}));
  static_cast<void>(
      result("plugin/list",
             {{"marketplaces",
               Value(Value::Array{Value(Value::Object{
                   {"name", Value("local")},
                   {"plugins", Value(Value::Array{Value(Value::Object{
                                   {"id", Value("plugin-a")},
                                   {"name", Value("Plugin A")}})})}})})}}));
  static_cast<void>(result(
      "app/list",
      {{"data", Value(Value::Array{Value(Value::Object{
                    {"id", Value("app-a")}, {"name", Value("App A")}})})}}));
  static_cast<void>(result("mcpServerStatus/list",
                           {{"data", Value(Value::Array{Value(Value::Object{
                                         {"name", Value("server-a")},
                                         {"status", Value("connected")}})})}}));

  NodeRef retainedModel;
  {
    auto read = graph.tryRead();
    const NodeRef models = read->find({NodeKind::Catalog, "model"});
    const NodeRef profiles =
        read->find({NodeKind::Catalog, "permissionProfile"});
    const NodeRef skills = read->find({NodeKind::Catalog, "skills"});
    const NodeRef hooks = read->find({NodeKind::Catalog, "hooks"});
    const NodeRef plugins = read->find({NodeKind::Catalog, "plugin"});
    const NodeRef apps = read->find({NodeKind::Catalog, "app"});
    const NodeRef servers = read->find({NodeKind::Catalog, "mcpServer"});
    const auto modelChildren = read->children(models);
    retainedModel = modelChildren.size() == 2 ? modelChildren[1] : NodeRef{};
    require(models && profiles && skills && hooks && plugins && apps &&
                servers && modelChildren.size() == 2 &&
                modelChildren[0]->id().kind == NodeKind::CatalogEntry &&
                read->children(profiles).size() == 1 &&
                read->children(profiles)[0]->id().kind ==
                    NodeKind::PermissionProfile &&
                read->children(skills).size() == 1 &&
                read->children(skills)[0]->id().kind == NodeKind::Skill &&
                read->children(hooks).size() == 1 &&
                read->children(hooks)[0]->id().kind == NodeKind::Hook &&
                read->children(plugins).size() == 1 &&
                read->children(plugins)[0]->id().kind == NodeKind::Plugin &&
                read->children(apps).size() == 1 &&
                read->children(apps)[0]->id().kind == NodeKind::App &&
                read->children(servers).size() == 1 &&
                read->children(servers)[0]->id().kind == NodeKind::McpServer &&
                field(read->state(models), "nextCursor") &&
                field(read->state(read->children(skills)[0]), "catalogScope"),
            "catalog envelopes retain paging facts while concrete ordered "
            "children use every declared natural entity kind");
  }

  static_cast<void>(result(
      "model/list",
      {{"data",
        Value(Value::Array{
            Value(Value::Object{{"id", Value("model-b")},
                                {"displayName", Value("Model B2")}}),
            Value(Value::Object{{"id", Value("model-c")},
                                {"displayName", Value("Model C")}})})}}));
  {
    auto read = graph.tryRead();
    const NodeRef models = read->find({NodeKind::Catalog, "model"});
    const auto children = read->children(models);
    const auto retainedState =
        retainedModel ? read->state(retainedModel) : nullptr;
    require(children.size() == 2,
            "authoritative catalog replacement has two current rows");
    require(!children.empty() && children[0] == retainedModel,
            "authoritative catalog replacement preserves stable retained "
            "NodeRefs and first-to-last provider order");
    require(field(retainedState, "displayName") &&
                field(retainedState, "displayName")->asString() &&
                *field(retainedState, "displayName")->asString() == "Model B2",
            "authoritative catalog replacement refreshes retained row state");
    require(!read->find({NodeKind::CatalogEntry, "scope:5:model:7:model-a"}),
            "authoritative catalog replacement retires omitted entity rows");
  }
}

void specializedNotificationFamiliesKeepCurrentSemantics() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto notify = [&](std::string method, Value::Object payload) {
    return updater.apply({DecodedMessageKind::ServerNotification,
                          std::move(method), std::nullopt, std::move(payload)});
  };

  static_cast<void>(notify(
      "item/started",
      {{"threadId", Value("semantic-notifications")},
       {"turnId", Value("turn-1")},
       {"item", Value(Value::Object{{"id", Value("target-1")},
                                    {"type", Value("commandExecution")}})}}));
  static_cast<void>(
      notify("item/autoApprovalReview/started",
             {{"threadId", Value("semantic-notifications")},
              {"turnId", Value("turn-1")},
              {"targetItemId", Value("target-1")},
              {"reviewId", Value("review-1")},
              {"action", Value(Value::Object{{"type", Value("command")}})},
              {"review", Value(Value::Object{{"status", Value("pending")}})}}));

  NodeRef review;
  NodeRef target;
  {
    auto read = graph.tryRead();
    const NodeRef turn = findTurn(*read, "semantic-notifications", "turn-1");
    review = findItem(*read, "semantic-notifications", "turn-1", "review-1");
    target = findItem(*read, "semantic-notifications", "turn-1", "target-1");
    const auto state = review ? read->state(review) : nullptr;
    require(turn && review && target && state &&
                state->status == NodeStatus::Running && field(state, "type") &&
                field(state, "type")->asString() &&
                *field(state, "type")->asString() == "autoApprovalReview" &&
                read->related(review, RelationKind::ReviewTarget) ==
                    std::vector<NodeRef>{target},
            "auto-review start creates one concrete review item related to "
            "its exact target item");
  }
  static_cast<void>(notify(
      "item/autoApprovalReview/completed",
      {{"threadId", Value("semantic-notifications")},
       {"turnId", Value("turn-1")},
       {"targetItemId", Value("target-1")},
       {"reviewId", Value("review-1")},
       {"decisionSource", Value("guardian")},
       {"review", Value(Value::Object{{"status", Value("approved")}})}}));
  {
    auto read = graph.tryRead();
    const NodeRef current =
        findItem(*read, "semantic-notifications", "turn-1", "review-1");
    const auto state = current ? read->state(current) : nullptr;
    require(current == review && state &&
                state->status == NodeStatus::Completed &&
                field(state, "decisionSource") &&
                read->related(current, RelationKind::ReviewTarget) ==
                    std::vector<NodeRef>{target},
            "auto-review completion updates the stable review and preserves "
            "its target relation");
  }

  static_cast<void>(notify("item/reasoning/summaryPartAdded",
                           {{"threadId", Value("semantic-notifications")},
                            {"turnId", Value("turn-1")},
                            {"itemId", Value("reasoning-1")},
                            {"summaryIndex", Value(2)}}));
  static_cast<void>(notify("item/reasoning/summaryTextDelta",
                           {{"threadId", Value("semantic-notifications")},
                            {"turnId", Value("turn-1")},
                            {"itemId", Value("reasoning-1")},
                            {"summaryIndex", Value(2)},
                            {"delta", Value("third part")}}));
  {
    auto read = graph.tryRead();
    const NodeRef reasoning =
        findItem(*read, "semantic-notifications", "turn-1", "reasoning-1");
    const auto state = reasoning ? read->state(reasoning) : nullptr;
    const Value *summary = field(state, "summary");
    const Value::Array *parts = summary ? summary->asArray() : nullptr;
    require(parts && parts->size() == 3 && (*parts)[2].asString() &&
                *(*parts)[2].asString() == "third part",
            "summary part boundaries materialize their indexed empty slot "
            "before later text deltas append");
  }

  static_cast<void>(notify("autoApprovalReview/strictReviewRequired",
                           {{"threadId", Value("semantic-notifications")},
                            {"turnId", Value("turn-1")},
                            {"startedAtMs", Value(15)}}));
  static_cast<void>(notify("thread/environment/connected",
                           {{"threadId", Value("semantic-notifications")},
                            {"environmentId", Value("environment-1")}}));
  static_cast<void>(notify("thread/environment/disconnected",
                           {{"threadId", Value("semantic-notifications")},
                            {"environmentId", Value("environment-1")},
                            {"reason", Value("closed")}}));
  static_cast<void>(
      notify("thread/compacted", {{"threadId", Value("semantic-notifications")},
                                  {"turnId", Value("turn-1")}}));
  static_cast<void>(
      notify("modelProvider/authRecoveryStarted",
             {{"provider", Value("openai")}, {"attempt", Value(2)}}));
  static_cast<void>(
      notify("modelProvider/authRecoveryCompleted",
             {{"provider", Value("openai")}, {"recovered", Value(true)}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread =
        read->find({NodeKind::Thread, "semantic-notifications"});
    const NodeRef turn = findTurn(*read, "semantic-notifications", "turn-1");
    const NodeRef provider = read->find({NodeKind::Catalog, "modelProvider"});
    const auto threadState = thread ? read->state(thread) : nullptr;
    const auto turnState = turn ? read->state(turn) : nullptr;
    const auto providerState = provider ? read->state(provider) : nullptr;
    require(threadState && turnState && providerState &&
                field(turnState, "strictReviewRequired") &&
                field(turnState, "strictReviewRequired")->asBool() &&
                *field(turnState, "strictReviewRequired")->asBool() &&
                field(threadState, "environmentConnected") &&
                field(threadState, "environmentConnected")->asBool() &&
                !*field(threadState, "environmentConnected")->asBool() &&
                field(threadState, "environmentStatus") &&
                field(threadState, "compacted") &&
                field(threadState, "lastCompactedTurnId") &&
                field(providerState, "authRecoveryActive") &&
                field(providerState, "authRecoveryActive")->asBool() &&
                !*field(providerState, "authRecoveryActive")->asBool() &&
                field(providerState, "recovered") &&
                providerState->status == NodeStatus::Completed,
            "review escalation, environment, compaction, and provider-auth "
            "families retain explicit current lifecycle facts");
  }
}

void reusedWireIdsRequireExactCurrentNodes() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const ProtocolRequestId reused("reused-request");

  const ApplyResult first =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/read", reused,
                     Value::Object{{"threadId", Value("old-thread")}}});
  const ApplyResult second =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/list", reused,
                     Value::Object{{"limit", Value(10)}}});
  require(first.primary && second.primary && first.primary != second.primary &&
              std::ranges::find(second.change.removed, first.primary) !=
                  second.change.removed.end(),
          "reusing a request id replaces rather than mutates its old "
          "Operation NodeRef");

  const std::uint64_t beforeLate = graph.publishedRevision();
  const ApplyResult late = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", reused,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("late-thread")}})}},
       first.primary});
  {
    auto read = graph.tryRead();
    require(!late.primary && late.change.empty() &&
                late.change.revision == beforeLate &&
                read->find({NodeKind::Operation, reused.canonical()}) ==
                    second.primary &&
                !read->find({NodeKind::Thread, "late-thread"}),
            "a late result retaining the replaced NodeRef cannot mutate the "
            "new operation or graph");
  }

  Value::Array currentThreads{
      Value(Value::Object{{"id", Value("current-thread")}})};
  const ApplyResult current =
      updater.apply({DecodedMessageKind::ClientResult, "thread/list", reused,
                     Value::Object{{"data", Value(std::move(currentThreads))}},
                     second.primary});
  {
    auto read = graph.tryRead();
    require(read->find({NodeKind::Thread, "current-thread"}) &&
                !read->find({NodeKind::Operation, reused.canonical()}) &&
                current.primary == second.primary &&
                std::ranges::find(current.change.removed, second.primary) !=
                    current.change.removed.end(),
            "the exact current operation accepts its result and is pruned");
  }
  const std::uint64_t beforeUncorrelatedResult = graph.publishedRevision();
  const ApplyResult uncorrelatedResult = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/list", reused,
       Value::Object{{"data", Value(Value::Array{Value(Value::Object{
                                  {"id", Value("uncorrelated")}})})}}});
  {
    auto read = graph.tryRead();
    require(
        uncorrelatedResult.change.empty() &&
            uncorrelatedResult.change.revision == beforeUncorrelatedResult &&
            !read->find({NodeKind::Thread, "uncorrelated"}),
        "a result without its admitted operation cannot update graph state");
  }

  const ProtocolRequestId interactionId("reused-interaction");
  const ApplyResult oldInteraction = updater.apply(
      {DecodedMessageKind::ServerRequest,
       "item/commandExecution/requestApproval", interactionId,
       Value::Object{{"threadId", Value("old-interaction-thread")}}});
  const ApplyResult newInteraction = updater.apply(
      {DecodedMessageKind::ServerRequest, "item/fileChange/requestApproval",
       interactionId,
       Value::Object{{"threadId", Value("new-interaction-thread")}}});
  require(oldInteraction.primary && newInteraction.primary &&
              oldInteraction.primary != newInteraction.primary &&
              std::ranges::find(newInteraction.change.removed,
                                oldInteraction.primary) !=
                  newInteraction.change.removed.end(),
          "reusing a server-request id creates a distinct Interaction "
          "NodeRef");
  const ApplyResult uncorrelatedResolution = updater.apply(
      {DecodedMessageKind::ServerNotification, "serverRequest/resolved",
       std::nullopt,
       Value::Object{{"requestId", Value("reused-interaction")}}});
  const ApplyResult staleResolution = updater.apply(
      {DecodedMessageKind::ServerNotification, "serverRequest/resolved",
       std::nullopt, Value::Object{{"requestId", Value("reused-interaction")}},
       oldInteraction.primary});
  {
    auto read = graph.tryRead();
    require(
        uncorrelatedResolution.change.empty() &&
            staleResolution.change.empty() &&
            read->find({NodeKind::Interaction, interactionId.canonical()}) ==
                newInteraction.primary,
        "neither an uncorrelated response nor an exact response for a retired "
        "interaction can resolve its replacement");
  }
  const ApplyResult exactResolution = updater.apply(
      {DecodedMessageKind::ServerNotification, "serverRequest/resolved",
       std::nullopt, Value::Object{{"requestId", Value("reused-interaction")}},
       newInteraction.primary});
  require(std::ranges::find(exactResolution.change.removed,
                            newInteraction.primary) !=
              exactResolution.change.removed.end(),
          "the exact current interaction resolves normally");
}

void keyedRuntimeNotificationsKeepIndependentCurrentState() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  const auto importResults = [](std::string_view itemType) {
    return Value::Array{
        Value(Value::Object{{"itemType", Value(itemType)},
                            {"successes", Value(Value::Array{})},
                            {"failures", Value(Value::Array{})}})};
  };
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "externalAgentConfig/import/progress", std::nullopt,
       Value::Object{{"importId", Value("import-a")},
                     {"itemTypeResults", Value(importResults("SKILLS"))}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "externalAgentConfig/import/progress", std::nullopt,
       Value::Object{{"importId", Value("import-b")},
                     {"itemTypeResults", Value(importResults("CONFIG"))}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification,
       "externalAgentConfig/import/completed", std::nullopt,
       Value::Object{{"importId", Value("import-a")},
                     {"itemTypeResults", Value(importResults("PLUGINS"))}}}));

  const auto fuzzyFiles = [](std::string_view path) {
    return Value::Array{
        Value(Value::Object{{"file_name", Value(path)},
                            {"match_type", Value("file")},
                            {"path", Value(path)},
                            {"root", Value("/workspace")},
                            {"score", Value(std::uint64_t{1})}})};
  };
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "fuzzyFileSearch/sessionUpdated",
       std::nullopt,
       Value::Object{{"sessionId", Value("search-a")},
                     {"query", Value("alpha")},
                     {"files", Value(fuzzyFiles("alpha.cpp"))}}}));
  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "fuzzyFileSearch/sessionUpdated", std::nullopt,
                     Value::Object{{"sessionId", Value("search-b")},
                                   {"query", Value("beta")},
                                   {"files", Value(fuzzyFiles("beta.cpp"))}}}));
  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "fuzzyFileSearch/sessionCompleted", std::nullopt,
                     Value::Object{{"sessionId", Value("search-a")}}}));

  static_cast<void>(updater.apply({DecodedMessageKind::ServerNotification,
                                   "account/login/completed", std::nullopt,
                                   Value::Object{{"loginId", Value("login-a")},
                                                 {"success", Value(true)},
                                                 {"error", Value(nullptr)}}}));
  static_cast<void>(updater.apply({DecodedMessageKind::ServerNotification,
                                   "account/login/completed", std::nullopt,
                                   Value::Object{{"loginId", Value("login-b")},
                                                 {"success", Value(false)},
                                                 {"error", Value("denied")}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "account/login/completed",
       std::nullopt,
       Value::Object{{"loginId", Value(nullptr)},
                     {"success", Value(true)},
                     {"error", Value(nullptr)},
                     {"onboardingEntrypoint", Value("life_sciences")}}}));

  auto read = graph.tryRead();
  const NodeRef importA =
      read->find({NodeKind::ExternalAgentImport, "import-a"});
  const NodeRef importB =
      read->find({NodeKind::ExternalAgentImport, "import-b"});
  const auto importAState = importA ? read->state(importA) : nullptr;
  const auto importBState = importB ? read->state(importB) : nullptr;
  const Value *importAResults = field(importAState, "itemTypeResults");
  const Value *importBResults = field(importBState, "itemTypeResults");
  const auto firstItemType = [](const Value *results) -> std::string {
    const Value::Array *items = results ? results->asArray() : nullptr;
    const Value::Object *item =
        items && !items->empty() ? items->front().asObject() : nullptr;
    const auto found =
        item ? item->find("itemType") : Value::Object::const_iterator{};
    const Value *type = item && found != item->end() ? &found->second : nullptr;
    return type && type->asString() ? *type->asString() : std::string{};
  };
  require(importA && importB && importA != importB && importAState &&
              importBState && importAState->status == NodeStatus::Completed &&
              importBState->status == NodeStatus::Running &&
              firstItemType(importAResults) == "PLUGINS" &&
              firstItemType(importBResults) == "CONFIG",
          "concurrent external-agent imports remain distinct by importId and "
          "completion updates only the addressed import");

  const NodeRef searchA =
      findProtocolNode(*read, NodeKind::FuzzyFileSearchSession, "search-a", 0);
  const NodeRef searchB =
      findProtocolNode(*read, NodeKind::FuzzyFileSearchSession, "search-b", 0);
  const auto searchAState = searchA ? read->state(searchA) : nullptr;
  const auto searchBState = searchB ? read->state(searchB) : nullptr;
  const Value *searchAQuery = field(searchAState, "query");
  const Value *searchBQuery = field(searchBState, "query");
  const Value *searchAFiles = field(searchAState, "files");
  require(searchA && searchB && searchA != searchB && searchAState &&
              searchBState && searchAState->status == NodeStatus::Completed &&
              searchBState->status == NodeStatus::Running && searchAQuery &&
              searchAQuery->asString() &&
              *searchAQuery->asString() == "alpha" && searchBQuery &&
              searchBQuery->asString() && *searchBQuery->asString() == "beta" &&
              searchAFiles && searchAFiles->asArray() &&
              searchAFiles->asArray()->size() == 1,
          "fuzzy-search completion addresses one connection-scoped session "
          "and retains its prior query and result snapshot");

  NodeRef loginA;
  NodeRef loginB;
  NodeRef nullLogin;
  std::size_t loginCount = 0;
  for (const NodeRef &node : read->orderedNodes()) {
    if (node->id().kind != NodeKind::LoginAttempt)
      continue;
    ++loginCount;
    const auto state = read->state(node);
    const Value *protocolId = field(state, "protocolId");
    if (protocolId && protocolId->asString() &&
        *protocolId->asString() == "login-a")
      loginA = node;
    else if (protocolId && protocolId->asString() &&
             *protocolId->asString() == "login-b")
      loginB = node;
    else if (protocolId && protocolId->isNull())
      nullLogin = node;
  }
  const auto loginAState = loginA ? read->state(loginA) : nullptr;
  const auto loginBState = loginB ? read->state(loginB) : nullptr;
  const auto nullLoginState = nullLogin ? read->state(nullLogin) : nullptr;
  const Value *nullProtocolId = field(nullLoginState, "protocolId");
  require(loginCount == 3 && loginA && loginB && nullLogin &&
              loginA != loginB && loginA != nullLogin && loginB != nullLogin &&
              loginAState->status == NodeStatus::Completed &&
              loginBState->status == NodeStatus::Failed &&
              nullLoginState->status == NodeStatus::Completed &&
              nullProtocolId && nullProtocolId->isNull(),
          "login completions retain independent valued loginId attempts and "
          "an explicit nullable-loginId attempt without collisions");
}

void turnErrorsUpdateAddressedStateWithoutLosingTheNotice() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const Value::Object retryError{
      {"message", Value("provider disconnected")},
      {"additionalDetails", Value("retrying shortly")},
      {"codexErrorInfo", Value("responseStreamDisconnected")}};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "error", std::nullopt,
       Value::Object{{"threadId", Value("error-thread")},
                     {"turnId", Value("error-turn")},
                     {"error", Value(retryError)},
                     {"willRetry", Value(true)}}}));

  {
    auto read = graph.tryRead();
    const NodeRef notice = read->find({NodeKind::Notice, "provider-notice"});
    const NodeRef thread = read->find({NodeKind::Thread, "error-thread"});
    const NodeRef turn = findTurn(*read, "error-thread", "error-turn");
    const auto noticeState = notice ? read->state(notice) : nullptr;
    const auto threadState = thread ? read->state(thread) : nullptr;
    const auto turnState = turn ? read->state(turn) : nullptr;
    const Value *threadError = field(threadState, "error");
    const Value *turnError = field(turnState, "error");
    const Value *threadRetry = field(threadState, "willRetry");
    const Value *turnRetry = field(turnState, "willRetry");
    require(notice && noticeState &&
                noticeState->status == NodeStatus::Failed && thread && turn &&
                read->parent(turn) == thread && threadError && turnError &&
                *threadError == Value(retryError) &&
                *turnError == Value(retryError) && threadRetry &&
                threadRetry->asBool() && *threadRetry->asBool() && turnRetry &&
                turnRetry->asBool() && *turnRetry->asBool(),
            "error remains a provider notice while atomically updating the "
            "addressed thread and scoped turn error/retry facts");
  }

  const Value::Object finalError{{"message", Value("retry exhausted")}};
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "error", std::nullopt,
       Value::Object{{"threadId", Value("error-thread")},
                     {"turnId", Value("error-turn")},
                     {"error", Value(finalError)},
                     {"willRetry", Value(false)}}}));
  auto read = graph.tryRead();
  const auto threadState =
      read->state(read->find({NodeKind::Thread, "error-thread"}));
  const auto turnState =
      read->state(findTurn(*read, "error-thread", "error-turn"));
  const Value *threadRetry = field(threadState, "willRetry");
  const Value *turnRetry = field(turnState, "willRetry");
  require(field(threadState, "error") &&
              *field(threadState, "error") == Value(finalError) &&
              field(turnState, "error") &&
              *field(turnState, "error") == Value(finalError) && threadRetry &&
              threadRetry->asBool() && !*threadRetry->asBool() && turnRetry &&
              turnRetry->asBool() && !*turnRetry->asBool(),
          "a later terminal turn error replaces current error state and "
          "clears willRetry on exactly the same thread and turn nodes");
}

void mcpServerNotificationsKeepCanonicalScope() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto apply = [&](std::string method, Value::Object payload) {
    static_cast<void>(
        updater.apply({DecodedMessageKind::ServerNotification,
                       std::move(method), std::nullopt, std::move(payload)}));
  };

  apply("mcpServer/startupStatus/updated",
        {{"name", Value("server-a")}, {"status", Value("ready")}});
  apply("mcpServer/startupStatus/updated",
        {{"name", Value("server-b")}, {"status", Value("failed")}});
  apply("mcpServer/oauthLogin/completed",
        {{"name", Value("server-a")}, {"success", Value(true)}});
  apply("mcpServer/startupStatus/updated", {{"threadId", Value("thread-one")},
                                            {"name", Value("server-a")},
                                            {"status", Value("starting")}});
  apply("mcpServer/event/stream/notification",
        {{"subscriptionId", Value("subscription-one")},
         {"notification", Value(Value::Object{{"method", Value("first")}})}});
  apply("mcpServer/event/stream/notification",
        {{"subscriptionId", Value("subscription-two")},
         {"notification", Value(Value::Object{{"method", Value("second")}})}});

  auto read = graph.tryRead();
  std::vector<NodeRef> servers;
  for (const NodeRef &node : read->orderedNodes())
    if (node->id().kind == NodeKind::McpServer)
      servers.push_back(node);

  const auto find = [&](std::string_view protocolId,
                        std::string_view threadId = {}) {
    return std::ranges::find_if(servers, [&](const NodeRef &node) {
      const auto state = read->state(node);
      const Value *thread = field(state, "threadId");
      const std::string actualThread =
          thread && thread->asString() ? *thread->asString() : std::string{};
      return protocolCanonicalId(*state, node) == protocolId &&
             actualThread == threadId;
    });
  };
  const auto globalA = find("server-a");
  const auto globalB = find("server-b");
  const auto threadA = find("server-a", "thread-one");
  const auto subscriptionOne = find("subscription-one");
  const auto subscriptionTwo = find("subscription-two");
  require(servers.size() == 5 && globalA != servers.end() &&
              globalB != servers.end() && threadA != servers.end() &&
              subscriptionOne != servers.end() &&
              subscriptionTwo != servers.end(),
          "MCP server and subscription notifications retain distinct "
          "canonical scopes");
  if (globalA != servers.end()) {
    const auto state = read->state(*globalA);
    require(field(state, "success") && field(state, "success")->asBool() &&
                *field(state, "success")->asBool(),
            "OAuth completion updates the matching global MCP server");
  }
  if (globalB != servers.end()) {
    const auto state = read->state(*globalB);
    require(field(state, "status") && field(state, "status")->asString() &&
                *field(state, "status")->asString() == "failed",
            "one MCP server update cannot overwrite another server");
  }
}

void interactionsAndRemovalKeepLifetime() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const ProtocolRequestId interactionId("approval-1");
  ApplyResult request =
      updater.apply({DecodedMessageKind::ServerRequest,
                     "item/commandExecution/requestApproval", interactionId,
                     Value::Object{{"threadId", Value("thread-approval")},
                                   {"turnId", Value("turn-approval")},
                                   {"itemId", Value("item-approval")}}});
  require(request.disposition == MessageDisposition::ReverseInteraction,
          "approval is a reverse interaction");

  NodeRef interaction;
  {
    auto read = graph.tryRead();
    interaction =
        read->find({NodeKind::Interaction, interactionId.canonical()});
    require(interaction &&
                read->state(interaction)->status == NodeStatus::Pending,
            "reverse request creates a pending interaction node");
    const auto targets =
        read->related(interaction, RelationKind::InteractionTarget);
    require(targets.size() == 1 &&
                protocolCanonicalId(*read->state(targets.front()),
                                    targets.front()) == "item-approval",
            "interaction directly relates to its addressed item");
    const NodeRef turn = findTurn(*read, "thread-approval", "turn-approval");
    const NodeRef thread = read->find({NodeKind::Thread, "thread-approval"});
    require(turn && thread && read->parent(targets.front()) == turn &&
                read->parent(turn) == thread,
            "interaction targets retain their addressed containment chain");
    require(read->related(thread, RelationKind::PendingInteraction).empty(),
            "thread ancestry does not duplicate pending membership");
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    require(runtime &&
                read->related(runtime, RelationKind::PendingInteraction) ==
                    std::vector<NodeRef>{interaction},
            "runtime directly indexes the complete pending interaction set");
  }

  GraphChange rejected = updater.recordInteractionResponse(interaction, "bridge rejected");
  require(!rejected.empty(), "rejected response updates interaction state");
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "thread-approval"});
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    require(read->state(interaction)->status == NodeStatus::Failed,
            "rejected response remains visibly failed");
    require(thread &&
                read->related(thread, RelationKind::PendingInteraction).empty(),
            "failed attention remains derived from its exact target ancestry");
    require(runtime &&
                read->related(runtime, RelationKind::PendingInteraction) ==
                    std::vector<NodeRef>{interaction},
            "a rejected response remains in the runtime interaction set");
  }

  GraphChange accepted = updater.resolveInteraction(interaction);
  require(accepted.removed.size() == 1 &&
              accepted.removed.front() == interaction,
          "accepted response removes and notifies with the same NodeRef");
  {
    auto read = graph.tryRead();
    require(!read->find({NodeKind::Interaction, interactionId.canonical()}),
            "resolved interaction leaves canonical indexes");
    require(read->retiredCount() == 1,
            "removed interaction stays reachable for Qt detachment");
    const NodeRef thread = read->find({NodeKind::Thread, "thread-approval"});
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    require(
        thread && runtime &&
            read->related(thread, RelationKind::PendingInteraction).empty() &&
            read->related(runtime, RelationKind::PendingInteraction).empty(),
        "interaction removal unlinks the sole runtime pending index");
  }

  const ProtocolRequestId externallyResolvedId("approval-externally-resolved");
  const NodeRef externallyResolved =
      updater
          .apply({DecodedMessageKind::ServerRequest,
                  "item/fileChange/requestApproval", externallyResolvedId,
                  Value::Object{{"threadId", Value("thread-approval")}}})
          .primary;
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "serverRequest/resolved",
       std::nullopt,
       Value::Object{{"requestId", Value("approval-externally-resolved")}},
       externallyResolved}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "thread-approval"});
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    require(
        thread && runtime &&
            read->related(thread, RelationKind::PendingInteraction).empty() &&
            read->related(runtime, RelationKind::PendingInteraction).empty(),
        "provider-side request resolution clears the sole pending index");
  }
}

void unknownAndNeutralAreIsolated() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("known-thread")},
                                          {"name", Value("Known")}})}}}));
  NodeRef known;
  std::shared_ptr<const NodeState> before;
  {
    auto read = graph.tryRead();
    known = read->find({NodeKind::Thread, "known-thread"});
    before = read->state(known);
  }

  const std::uint64_t beforeNeutral = graph.publishedRevision();
  ApplyResult neutral = updater.apply(
      {DecodedMessageKind::ServerNotification, "rawResponse/completed",
       std::nullopt, Value::Object{{"secret", Value("not retained")}}});
  require(neutral.knownMethod && neutral.change.empty() &&
              graph.publishedRevision() == beforeNeutral,
          "known raw-response event is explicitly state-neutral");

  ApplyResult unknown =
      updater.apply({DecodedMessageKind::ServerNotification,
                     "future/newAlternative", std::nullopt,
                     Value::Object{{"threadId", Value("known-thread")},
                                   {"newData", Value(7)}}});
  require(!unknown.knownMethod && !unknown.change.empty(),
          "unknown alternative is retained in its own changed node");
  {
    auto read = graph.tryRead();
    require(read->state(known) == before,
            "unknown alternative cannot corrupt addressed known state");
    bool foundUnknown = false;
    for (const NodeRef &node : read->orderedNodes()) {
      if (node->id().kind == NodeKind::UnknownProtocol)
        foundUnknown = true;
    }
    require(foundUnknown, "unknown alternative has a discoverable node");
  }

  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "future/newAlternative", std::nullopt,
                     Value::Object{{"threadId", Value("known-thread")},
                                   {"future", Value("latest")}}}));
  {
    auto read = graph.tryRead();
    std::size_t unknownCount = 0;
    for (const NodeRef &node : read->orderedNodes())
      unknownCount += node->id().kind == NodeKind::UnknownProtocol ? 1U : 0U;
    require(unknownCount == 1 && read->state(known) == before,
            "repeated unknown alternatives replace current fallback state "
            "without creating a journal or mutating known state");
  }
}

void lifecycleFactsAndRemovalPreserveThreadHierarchy() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  Value::Array threads{
      Value(Value::Object{{"id", Value("lifecycle-parent")}}),
      Value(Value::Object{{"id", Value("lifecycle-child")},
                          {"parentThreadId", Value("lifecycle-parent")}}),
      Value(Value::Object{{"id", Value("lifecycle-grandchild")},
                          {"parentThreadId", Value("lifecycle-child")}})};
  static_cast<void>(applyCorrelatedResult(
      updater, {DecodedMessageKind::ClientResult, "thread/list",
                ProtocolRequestId("lifecycle-list"),
                Value::Object{{"data", Value(std::move(threads))}}}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/archived", std::nullopt,
       Value::Object{{"threadId", Value("lifecycle-parent")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef parent = read->find({NodeKind::Thread, "lifecycle-parent"});
    const auto state = read->state(parent);
    const Value *archived = field(state, "archived");
    require(
        archived && archived->asBool() && *archived->asBool() &&
            canonicalIds(read->related(runtime, RelationKind::RootThread)) ==
                std::vector<std::string>{"lifecycle-parent"},
        "archive is retained as a lifecycle fact without deleting the "
        "visible thread");
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/closed", std::nullopt,
       Value::Object{{"threadId", Value("lifecycle-parent")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef parent = read->find({NodeKind::Thread, "lifecycle-parent"});
    require(parent && read->state(parent)->status == NodeStatus::NotLoaded,
            "thread/closed marks provider loading state without removal");
  }

  for (const std::string status : {"unsubscribed", "notSubscribed", "notLoaded"}) {
      static_cast<void>(applyCorrelatedResult(updater,
                                              {DecodedMessageKind::ClientResult, "thread/unsubscribe", {}, {{"status", Value(status)}}},
                                              {{"threadId", Value("lifecycle-parent")}}));
      auto read = graph.tryRead();
      const NodeRef parent = read->find({NodeKind::Thread, "lifecycle-parent"});
      require(parent && read->state(parent)->status == NodeStatus::NotLoaded &&
                  exactStringFromValue(field(read->state(parent), "status")) == "notLoaded",
              "unsubscribe result status cannot overwrite a confirmed thread closure");
  }

  const ApplyResult deleted = updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
       Value::Object{{"threadId", Value("lifecycle-parent")}}});
  require(deleted.change.removed.size() == 1,
          "deleting a thread does not delete independently retained child "
          "threads");
  {
    auto read = graph.tryRead();
    const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
    const NodeRef child = read->find({NodeKind::Thread, "lifecycle-child"});
    const NodeRef grandchild =
        read->find({NodeKind::Thread, "lifecycle-grandchild"});
    require(canonicalIds(read->related(runtime, RelationKind::RootThread)) ==
                    std::vector<std::string>{"lifecycle-child"} &&
                child && grandchild &&
                read->related(child, RelationKind::StructuralChildThread) ==
                    std::vector<NodeRef>{grandchild},
            "parent removal promotes direct children and preserves their "
            "descendant hierarchy");
  }
}

void childReadCannotEraseSpawnOwnershipOrDisplaceRoot() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  for (const std::string_view id : {"selected-root", "selected-child"})
    static_cast<void>(updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
         Value::Object{{"thread", Value(Value::Object{{"id", Value(id)}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("selected-root")},
           {"turnId", Value("selected-root-turn")},
           {"item", Value(Value::Object{
                        {"id", Value("selected-spawn")},
                        {"type", Value("subAgentActivity")},
                        {"agentThreadId", Value("selected-child")}})}}}));

  const ProtocolRequestId readId("selected-child-read");
  const ApplyResult request =
      updater.apply({DecodedMessageKind::ClientRequest, "thread/read", readId,
                     Value::Object{{"threadId", Value("selected-child")}}});
  Value::Object childSnapshot{{"id", Value("selected-child")},
                              {"parentThreadId", Value(nullptr)},
                              {"turns", Value(Value::Array{})}};
  static_cast<void>(
      updater.apply({DecodedMessageKind::ClientResult, "thread/read", readId,
                     Value::Object{{"thread", Value(std::move(childSnapshot))}},
                     request.primary}));

  auto read = graph.tryRead();
  const NodeRef runtime = read->find({NodeKind::Runtime, "runtime"});
  const NodeRef root = read->find({NodeKind::Thread, "selected-root"});
  const NodeRef child = read->find({NodeKind::Thread, "selected-child"});
  require(runtime && root && child &&
              read->related(runtime, RelationKind::RootThread) ==
                  std::vector<NodeRef>{root} &&
              read->related(root, RelationKind::AgentChildThread) ==
                  std::vector<NodeRef>{child} &&
              read->related(child, RelationKind::ThreadOwner) ==
                  std::vector<NodeRef>{root},
          "hydrating a selected spawned child cannot erase its agent owner, "
          "promote it to root, or displace the visible root thread");
}

void deletionUnlinksWholeGraph() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("delete-thread")},
           {"turn", Value(Value::Object{{"id", Value("delete-turn")}})}}}));
  NodeRef removed;
  NodeRef removedTurn;
  {
    auto read = graph.tryRead();
    removed = read->find({NodeKind::Thread, "delete-thread"});
    removedTurn = findTurn(*read, "delete-thread", "delete-turn");
  }
  ApplyResult result = updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
       Value::Object{{"threadId", Value("delete-thread")}}});
  require(
      result.change.removed.size() == 2 &&
          std::find(result.change.removed.begin(), result.change.removed.end(),
                    removed) != result.change.removed.end() &&
          std::find(result.change.removed.begin(), result.change.removed.end(),
                    removedTurn) != result.change.removed.end(),
      "thread deletion queues stable references for its whole contained "
      "lifecycle");
  {
    auto read = graph.tryRead();
    require(!read->live(removed), "removed node is no longer live");
    require(read->children(removed).empty(),
            "removed thread is unlinked from child turns");
    NodeRef turn = findTurn(*read, "delete-thread", "delete-turn");
    require(!turn && !read->live(removedTurn),
            "contained turns are removed rather than retained as orphans");
  }
}

void largeThreadDeletionIsNearLinear() {
  const auto measure = [](std::size_t itemCount) {
    NodeGraph graph;
    ProtocolUpdater updater(graph);
    {
      auto write = graph.write();
      NodeRef runtime = write.upsert({NodeKind::Runtime, "runtime"});
      NodeRef thread = write.upsert({NodeKind::Thread, "bulk-delete-thread"});
      NodeRef turn = write.upsert(
          scopedTurnNodeId("bulk-delete-thread", "bulk-delete-turn"));
      write.setParent(thread, turn);
      write.relate(runtime, RelationKind::RootThread, thread);
      for (std::size_t index = 0; index < itemCount; ++index) {
        NodeState state;
        state.fields = {{"type", Value("agentMessage")},
                        {"protocolId", Value(std::to_string(index))}};
        NodeRef item =
            write.upsert(scopedItemNodeId(turn->id(), std::to_string(index)),
                         std::move(state));
        write.setParent(turn, item);
      }
      static_cast<void>(write.finish());
    }

    const auto started = std::chrono::steady_clock::now();
    const ApplyResult result = updater.apply(
        {DecodedMessageKind::ServerNotification, "thread/deleted", std::nullopt,
         Value::Object{{"threadId", Value("bulk-delete-thread")}}});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    auto read = graph.tryRead();
    const bool valid = result.change.removed.size() == itemCount + 2 && read &&
                       !read->find({NodeKind::Thread, "bulk-delete-thread"}) &&
                       read->retiredCount() == itemCount + 2;
    return std::pair{valid, elapsed};
  };

  const auto [smallValid, smallElapsed] = measure(1500);
  const auto [largeValid, largeElapsed] = measure(3000);
  require(
      smallValid && largeValid &&
          codexui::testing::timingLimit(
              largeElapsed <= smallElapsed * 3 + std::chrono::milliseconds(25)),
      "large canonical thread deletion scales approximately linearly");
  std::cout
      << "thread-delete ns (1500 / 3000 items): "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(smallElapsed)
             .count()
      << " / "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(largeElapsed)
             .count()
      << '\n';
}

void smallHistoryPagesIgnoreUnrelatedGraphCardinality() {
  constexpr std::size_t Repetitions = 128;
  const auto measure = [](std::size_t itemCount) {
    NodeGraph graph;
    ProtocolUpdater updater(graph);
    NodeRef thread;
    NodeRef turn;
    NodeRef item;
    NodeRef unrelatedTurn;
    NodeRef firstUnrelated;
    NodeRef lastUnrelated;
    {
      auto write = graph.write();
      thread = write.upsert({NodeKind::Thread, "page-count-thread"});
      turn = write.upsert(
          scopedTurnNodeId("page-count-thread", "overlapping-turn"));
      write.setParent(thread, turn);
      NodeState itemState;
      itemState.fields = {{"type", Value("agentMessage")},
                          {"protocolId", Value("overlapping-item")}};
      item = write.upsert(scopedItemNodeId(turn->id(), "overlapping-item"),
                          std::move(itemState));
      write.replaceChildren(turn, std::array{item});
      const NodeRef unrelatedThread =
          write.upsert({NodeKind::Thread, "unrelated-thread"});
      unrelatedTurn =
          write.upsert(scopedTurnNodeId("unrelated-thread", "unrelated-turn"));
      write.setParent(unrelatedThread, unrelatedTurn);
      std::vector<NodeRef> items;
      items.reserve(itemCount);
      for (std::size_t index = 0; index < itemCount; ++index) {
        NodeState state;
        state.fields = {{"type", Value("agentMessage")},
                        {"protocolId", Value(std::to_string(index))}};
        items.push_back(write.upsert(
            scopedItemNodeId(unrelatedTurn->id(), std::to_string(index)),
            std::move(state)));
      }
      firstUnrelated = items.front();
      lastUnrelated = items.back();
      write.replaceChildren(unrelatedTurn, items);
      static_cast<void>(write.finish());
    }

    std::size_t requestNumber = 0;
    const auto applySmallPage = [&] {
      const ProtocolRequestId requestId(
          "page-count:" + std::to_string(itemCount) + ':' +
          std::to_string(++requestNumber));
      const ApplyResult request = updater.apply(
          {DecodedMessageKind::ClientRequest, "thread/turns/list", requestId,
           Value::Object{{"threadId", Value("page-count-thread")}}});
      if (!request.primary)
        return false;
      Value::Object overlappingTurn{
          {"id", Value("overlapping-turn")},
          {"items", Value(Value::Array{Value(
                        Value::Object{{"id", Value("overlapping-item")},
                                      {"type", Value("agentMessage")}})})}};
      const ApplyResult result = updater.apply(
          {DecodedMessageKind::ClientResult, "thread/turns/list", requestId,
           Value::Object{
               {"data", Value(Value::Array{Value(std::move(overlappingTurn))})},
               {"nextCursor", Value(nullptr)}},
           request.primary});
      return result.primary == request.primary;
    };
    bool valid = applySmallPage();
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t repetition = 0; repetition < Repetitions; ++repetition)
      valid = applySmallPage() && valid;
    const auto elapsed = std::chrono::steady_clock::now() - started;

    auto read = graph.tryRead();
    valid = valid && read &&
            read->children(turn) == std::vector<NodeRef>{item} &&
            read->childCount(unrelatedTurn) == itemCount &&
            read->live(firstUnrelated) && read->live(lastUnrelated);
    return std::pair{valid, elapsed};
  };

  const auto [smallValid, smallElapsed] = measure(1000);
  const auto [largeValid, largeElapsed] = measure(10000);
  require(
      smallValid && largeValid &&
          codexui::testing::timingLimit(
              largeElapsed <= smallElapsed * 4 + std::chrono::milliseconds(10)),
      "small history-page work is independent of unrelated graph Item "
      "cardinality");
  std::cout
      << "small-history-page ns (1000 / 10000 unrelated): "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(smallElapsed)
             .count()
      << " / "
      << std::chrono::duration_cast<std::chrono::nanoseconds>(largeElapsed)
             .count()
      << '\n';
}

void correlatedThreadReadsPreserveOnlyInterveningLiveState() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("merging-read-thread")},
                                          {"cwd", Value("/old/cwd")}})}}}));

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("merging-read-thread")},
           {"turn", Value(Value::Object{{"id", Value("stale-empty-turn")},
                                        {"status", Value("inProgress")}})}}}));
  NodeRef staleEmptyTurn;
  {
    auto read = graph.tryRead();
    staleEmptyTurn =
        findTurn(*read, "merging-read-thread", "stale-empty-turn");
  }

  const ProtocolRequestId mergingReadId("merging-thread-read");
  const ApplyResult mergingRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", mergingReadId,
       Value::Object{{"threadId", Value("merging-read-thread")}}});
  require(static_cast<bool>(mergingRequest.primary),
          "correlated merging read exposes its exact operation");

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("merging-read-thread")},
           {"turn", Value(Value::Object{{"id", Value("live-turn")},
                                        {"status", Value("inProgress")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/plan/delta", std::nullopt,
       Value::Object{{"threadId", Value("merging-read-thread")},
                     {"turnId", Value("live-turn")},
                     {"itemId", Value("live-plan")},
                     {"delta", Value("live plan text")}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("merging-read-thread")},
           {"turnId", Value("live-turn")},
           {"startedAtMs", Value(std::uint64_t{50})},
           {"item", Value(Value::Object{{"id", Value("live-admission")},
                                        {"type", Value("agentMessage")},
                                        {"text", Value("new live item")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{{"threadId", Value("merging-read-thread")},
                     {"turnId", Value("new-live-turn")},
                     {"completedAtMs", Value(std::uint64_t{60})},
                     {"item", Value(Value::Object{
                                  {"id", Value("new-you")},
                                  {"type", Value("userMessage")},
                                  {"text", Value("new authored text")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "turn/started", std::nullopt,
       Value::Object{
           {"threadId", Value("merging-read-thread")},
           {"turn", Value(Value::Object{{"id", Value("empty-live-turn")},
                                        {"status", Value("inProgress")}})}}}));
  NodeRef liveAdmission;
  NodeRef newLiveTurn;
  NodeRef newYou;
  NodeRef emptyLiveTurn;
  {
    auto read = graph.tryRead();
    liveAdmission =
        findItem(*read, "merging-read-thread", "live-turn", "live-admission");
    newLiveTurn = findTurn(*read, "merging-read-thread", "new-live-turn");
    newYou = findItem(*read, "merging-read-thread", "new-live-turn", "new-you");
    emptyLiveTurn =
        findTurn(*read, "merging-read-thread", "empty-live-turn");
  }
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/name/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("merging-read-thread")},
                     {"threadName", Value("Live thread name")}}}));
  Value::Array snapshotItems{Value(Value::Object{
      {"id", Value("snapshot-item")}, {"type", Value("agentMessage")}})};
  Value::Object snapshotTurn{{"id", Value("snapshot-turn")},
                             {"items", Value(std::move(snapshotItems))}};
  Value::Array staleLiveItems{
      Value(Value::Object{{"id", Value("live-plan")},
                          {"type", Value("plan")},
                          {"text", Value("stale snapshot text")}})};
  Value::Object staleLiveTurn{{"id", Value("live-turn")},
                              {"status", Value("completed")},
                              {"items", Value(std::move(staleLiveItems))}};
  Value::Array snapshotTurns{Value(std::move(snapshotTurn)),
                             Value(std::move(staleLiveTurn))};
  Value::Object mergingThread{{"id", Value("merging-read-thread")},
                              {"name", Value("Stale snapshot name")},
                              {"cwd", Value("/authoritative/cwd")},
                              {"turns", Value(std::move(snapshotTurns))}};
  DecodedMessage mergingResult{
      DecodedMessageKind::ClientResult, "thread/read", mergingReadId,
      Value::Object{{"thread", Value(std::move(mergingThread))}},
      mergingRequest.primary};
  const ApplyResult merged = updater.apply(std::move(mergingResult));
  {
    auto read = graph.tryRead();
    const NodeRef thread =
        read->find({NodeKind::Thread, "merging-read-thread"});
    const NodeRef liveTurn =
        findTurn(*read, "merging-read-thread", "live-turn");
    const NodeRef livePlan =
        findItem(*read, "merging-read-thread", "live-turn", "live-plan");
    const NodeRef snapshotTurn =
        findTurn(*read, "merging-read-thread", "snapshot-turn");
    const Value *text = field(read->state(livePlan), "text");
    const Value *name = field(read->state(thread), "name");
    const Value *cwd = field(read->state(thread), "cwd");
    const Value *type = field(read->state(livePlan), "type");
    require(!read->find(mergingRequest.primary->id()) && thread && liveTurn &&
                livePlan && liveAdmission && newLiveTurn && newYou &&
                snapshotTurn &&
                protocolIds(*read, read->children(thread)) ==
                    std::vector<std::string>{"snapshot-turn", "live-turn",
                                             "new-live-turn",
                                             "empty-live-turn"} &&
                read->children(liveTurn) ==
                    std::vector<NodeRef>{livePlan, liveAdmission} &&
                read->find(liveAdmission->id()) == liveAdmission &&
                read->state(liveAdmission)->status == NodeStatus::Running &&
                read->find(newLiveTurn->id()) == newLiveTurn &&
                read->find(newYou->id()) == newYou &&
                read->parent(newYou) == newLiveTurn &&
                emptyLiveTurn &&
                read->find(emptyLiveTurn->id()) == emptyLiveTurn &&
                read->children(emptyLiveTurn).empty() &&
                read->state(emptyLiveTurn)->status == NodeStatus::Running &&
                staleEmptyTurn && !read->find(staleEmptyTurn->id()) &&
                !read->live(staleEmptyTurn) &&
                read->related(newLiveTurn, RelationKind::TurnRootItem) ==
                    std::vector<NodeRef>{newYou} &&
                read->state(newYou)->status == NodeStatus::Completed &&
                std::ranges::find(merged.change.removed, liveAdmission) ==
                    merged.change.removed.end() &&
                std::ranges::find(merged.change.removed, newLiveTurn) ==
                    merged.change.removed.end() &&
                std::ranges::find(merged.change.removed, newYou) ==
                    merged.change.removed.end() &&
                std::ranges::find(merged.change.removed, emptyLiveTurn) ==
                    merged.change.removed.end() &&
                std::ranges::find(merged.change.removed, staleEmptyTurn) !=
                    merged.change.removed.end() &&
                text && text->asString() &&
                *text->asString() == "live plan text" && type &&
                type->asString() && *type->asString() == "plan" &&
                read->state(liveTurn)->status == NodeStatus::Running && name &&
                name->asString() && *name->asString() == "Live thread name" &&
                cwd && cwd->asString() &&
                *cwd->asString() == "/authoritative/cwd" &&
                std::ranges::find(merged.change.affected, livePlan) !=
                    merged.change.affected.end() &&
                read->changedRevision(livePlan) == merged.change.revision,
            "an intervening live plan mutation preserves newer text while "
            "hydrating its missing authoritative type without replacing newer "
            "top-level or turn state");
  }

  NodeGraph replacingGraph;
  ProtocolUpdater replacingUpdater(replacingGraph);
  static_cast<void>(replacingUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("replacing-read-thread")},
           {"turnId", Value("old-turn")},
           {"item", Value(Value::Object{{"id", Value("old-item")},
                                        {"type", Value("agentMessage")}})}}}));
  NodeRef replacedTurn;
  NodeRef replacedItem;
  {
    auto read = replacingGraph.tryRead();
    replacedTurn = findTurn(*read, "replacing-read-thread", "old-turn");
    replacedItem =
        findItem(*read, "replacing-read-thread", "old-turn", "old-item");
  }
  const ProtocolRequestId replacingReadId("replacing-thread-read");
  const ApplyResult replacingRequest = replacingUpdater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", replacingReadId,
       Value::Object{{"threadId", Value("replacing-read-thread")}}});
  require(static_cast<bool>(replacingRequest.primary),
          "correlated replacing read exposes its exact operation");
  static_cast<void>(replacingUpdater.apply(
      {DecodedMessageKind::ServerNotification, "thread/name/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("unrelated-thread")},
                     {"threadName", Value("Unrelated change")}}}));
  Value::Array freshItems{Value(Value::Object{
      {"id", Value("fresh-item")}, {"type", Value("agentMessage")}})};
  Value::Object freshTurn{{"id", Value("fresh-turn")},
                          {"items", Value(std::move(freshItems))}};
  Value::Array freshTurns{Value(std::move(freshTurn))};
  Value::Object replacingThread{{"id", Value("replacing-read-thread")},
                                {"name", Value("Fresh snapshot name")},
                                {"turns", Value(std::move(freshTurns))}};
  DecodedMessage replacingResult{
      DecodedMessageKind::ClientResult, "thread/read", replacingReadId,
      Value::Object{{"thread", Value(std::move(replacingThread))}},
      replacingRequest.primary};
  const ApplyResult replaced =
      replacingUpdater.apply(std::move(replacingResult));
  {
    auto read = replacingGraph.tryRead();
    const NodeRef thread =
        read->find({NodeKind::Thread, "replacing-read-thread"});
    const NodeRef freshTurn =
        findTurn(*read, "replacing-read-thread", "fresh-turn");
    const Value *name = field(read->state(thread), "name");
    require(thread && freshTurn && replacedTurn && replacedItem &&
                read->children(thread) == std::vector<NodeRef>{freshTurn} &&
                !findTurn(*read, "replacing-read-thread", "old-turn") &&
                !read->find(replacedItem->id()) && !read->live(replacedTurn) &&
                !read->live(replacedItem) &&
                std::ranges::find(replaced.change.removed, replacedTurn) !=
                    replaced.change.removed.end() &&
                name && name->asString() &&
                *name->asString() == "Fresh snapshot name",
            "an unrelated thread mutation does not prevent the correlated "
            "read from retiring omitted addressed-thread history");
  }

  NodeGraph omittedDeltaGraph;
  ProtocolUpdater omittedDeltaUpdater(omittedDeltaGraph);
  static_cast<void>(omittedDeltaUpdater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("omitted-delta")}})}}}));
  const ProtocolRequestId omittedDeltaReadId("omitted-delta-read");
  const ApplyResult omittedDeltaRequest = omittedDeltaUpdater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", omittedDeltaReadId,
       Value::Object{{"threadId", Value("omitted-delta")}}});
  static_cast<void>(omittedDeltaUpdater.apply(
      {DecodedMessageKind::ServerNotification, "item/plan/delta", std::nullopt,
       Value::Object{{"threadId", Value("omitted-delta")},
                     {"turnId", Value("omitted-delta-turn")},
                     {"itemId", Value("omitted-delta-item")},
                     {"delta", Value("post-request delta")}}}));
  NodeRef omittedDeltaTurn;
  NodeRef omittedDeltaItem;
  {
    auto read = omittedDeltaGraph.tryRead();
    omittedDeltaTurn = findTurn(*read, "omitted-delta", "omitted-delta-turn");
    omittedDeltaItem = findItem(*read, "omitted-delta", "omitted-delta-turn",
                                "omitted-delta-item");
  }
  const ApplyResult omittedDeltaResult = omittedDeltaUpdater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", omittedDeltaReadId,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("omitted-delta")},
                                          {"turns", Value(Value::Array{})}})}},
       omittedDeltaRequest.primary});
  {
    auto read = omittedDeltaGraph.tryRead();
    require(omittedDeltaTurn && omittedDeltaItem &&
                !read->find(omittedDeltaTurn->id()) &&
                !read->find(omittedDeltaItem->id()) &&
                !read->live(omittedDeltaTurn) &&
                !read->live(omittedDeltaItem) &&
                std::ranges::find(omittedDeltaResult.change.removed,
                                  omittedDeltaItem) !=
                    omittedDeltaResult.change.removed.end(),
            "an authoritative replacement retires an omitted provider delta "
            "created after the request instead of retaining a detached "
            "untyped node");
  }
}

void chosenNameOverlaySurvivesUntilMatchingAcknowledgement() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  {
    auto write = graph.write();
    NodeState state;
    state.fields = {{"name", Value("Chosen name")},
                    {"localNameOverlay", Value("Chosen name")}};
    static_cast<void>(
        write.upsert({NodeKind::Thread, "named-thread"}, std::move(state)));
    static_cast<void>(write.finish());
  }

  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{{"thread", Value(Value::Object{
                                    {"id", Value("named-thread")},
                                    {"name", Value("Provider default")}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/name/updated",
       std::nullopt,
       Value::Object{{"threadId", Value("named-thread")},
                     {"threadName", Value("Out-of-order name")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "named-thread"});
    const Value *overlay = field(read->state(thread), "localNameOverlay");
    require(overlay && overlay->asString() &&
                *overlay->asString() == "Chosen name",
            "provider handoff or mismatched notification dropped the chosen "
            "name overlay");
  }

  static_cast<void>(
      updater.apply({DecodedMessageKind::ServerNotification,
                     "thread/name/updated", std::nullopt,
                     Value::Object{{"threadId", Value("named-thread")},
                                   {"threadName", Value("Chosen name")}}}));
  {
    auto read = graph.tryRead();
    const NodeRef thread = read->find({NodeKind::Thread, "named-thread"});
    const auto state = read->state(thread);
    const Value *name = field(state, "name");
    require(field(state, "localNameOverlay") == nullptr && name &&
                name->asString() && *name->asString() == "Chosen name",
            "matching app-server acknowledgement did not retire the local "
            "name overlay cleanly");
  }
}

void authoritativeReplacementRetiresItemsAndPreservesLocalTail() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto item = [](std::string id) {
    return Value(Value::Object{{"id", Value(std::move(id))},
                               {"type", Value("agentMessage")}});
  };
  const auto turn = [&](std::string id, Value::Array items) {
    return Value(Value::Object{{"id", Value(std::move(id))},
                               {"items", Value(std::move(items))}});
  };
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("replace-membership")},
                {"turns",
                 Value(Value::Array{
                     turn("retained-turn",
                          {item("retained-item"), item("omitted-item")}),
                     turn("omitted-turn", {item("omitted-child")})})}})}}}));

  NodeRef omittedItem;
  NodeRef omittedTurn;
  NodeRef omittedChild;
  NodeRef localTurn;
  NodeRef localPrompt;
  {
    auto write = graph.write();
    const NodeRef threadNode =
        write.find({NodeKind::Thread, "replace-membership"});
    omittedItem = write.find(scopedItemNodeId(
        scopedTurnNodeId("replace-membership", "retained-turn"),
        "omitted-item"));
    omittedTurn =
        write.find(scopedTurnNodeId("replace-membership", "omitted-turn"));
    omittedChild = write.find(
        scopedItemNodeId(scopedTurnNodeId("replace-membership", "omitted-turn"),
                         "omitted-child"));
    NodeState localTurnState;
    localTurnState.status = NodeStatus::Pending;
    localTurnState.fields = {{"type", Value("localTurn")},
                             {"local", Value(true)}};
    localTurn = write.upsert({NodeKind::Turn, "local-turn:protected"},
                             std::move(localTurnState));
    NodeState localPromptState;
    localPromptState.status = NodeStatus::Pending;
    localPromptState.fields = {{"type", Value("localPrompt")},
                               {"local", Value(true)},
                               {"text", Value("authored locally")}};
    localPrompt = write.upsert({NodeKind::Item, "local-prompt:protected"},
                               std::move(localPromptState));
    write.setParent(threadNode, localTurn);
    write.setParent(localTurn, localPrompt);
    static_cast<void>(write.finish());
  }

  const ProtocolRequestId requestId("replace-membership-read");
  const ApplyResult request = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/read", requestId,
       Value::Object{{"threadId", Value("replace-membership")}}});
  const ApplyResult replacement = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/read", requestId,
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("replace-membership")},
                {"turns", Value(Value::Array{turn(
                              "retained-turn", {item("retained-item")})})}})}},
       request.primary});

  auto read = graph.tryRead();
  const NodeRef threadNode =
      read->find({NodeKind::Thread, "replace-membership"});
  const NodeRef retainedTurn =
      findTurn(*read, "replace-membership", "retained-turn");
  require(threadNode && retainedTurn && omittedItem && omittedTurn &&
              omittedChild && !read->find(omittedItem->id()) &&
              !read->find(omittedTurn->id()) &&
              !read->find(omittedChild->id()) && !read->live(omittedItem) &&
              !read->live(omittedTurn) && !read->live(omittedChild) &&
              std::ranges::find(replacement.change.removed, omittedItem) !=
                  replacement.change.removed.end(),
          "authoritative replacement retires omitted provider items and whole "
          "provider turns instead of leaving resolvable orphans");
  require(read->find(localTurn->id()) == localTurn &&
              read->find(localPrompt->id()) == localPrompt &&
              read->parent(localTurn) == threadNode &&
              read->parent(localPrompt) == localTurn &&
              read->children(threadNode) ==
                  std::vector<NodeRef>{retainedTurn, localTurn},
          "authoritative replacement preserves the exact explicit local "
          "optimistic tail and its stable NodeRefs");
}

void revertReplacesAuthoritativeHistory() {
  NodeGraph graph;
  ProtocolUpdater updater(graph);
  const auto turn = [](std::string id, std::string itemId) {
    return Value(
        Value::Object{{"id", Value(std::move(id))},
                      {"status", Value("completed")},
                      {"items", Value(Value::Array{Value(Value::Object{
                                    {"id", Value(std::move(itemId))},
                                    {"type", Value("agentMessage")}})})}});
  };
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "thread/started", std::nullopt,
       Value::Object{
           {"thread",
            Value(Value::Object{
                {"id", Value("history-mutation")},
                {"turns", Value(Value::Array{turn("turn-1", "item-1"),
                                             turn("turn-2", "item-2"),
                                             turn("turn-3", "item-3")})}})}}}));
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/started", std::nullopt,
       Value::Object{
           {"threadId", Value("history-mutation")},
           {"turnId", Value("turn-2")},
           {"item", Value(Value::Object{{"id", Value("item-2-omitted")},
                                        {"type", Value("agentMessage")}})}}}));
  NodeRef removedTurn;
  NodeRef removedItem;
  NodeRef removedRetainedTurnItem;
  {
    auto read = graph.tryRead();
    removedTurn = findTurn(*read, "history-mutation", "turn-3");
    removedItem = findItem(*read, "history-mutation", "turn-3", "item-3");
    removedRetainedTurnItem =
        findItem(*read, "history-mutation", "turn-2", "item-2-omitted");
  }

  NodeRef firstTurn;
  NodeRef secondTurn;
  {
    auto read = graph.tryRead();
    firstTurn = findTurn(*read, "history-mutation", "turn-1");
    secondTurn = findTurn(*read, "history-mutation", "turn-2");
  }

  const ProtocolRequestId revertId("revert-history");
  const ApplyResult revertRequest = updater.apply(
      {DecodedMessageKind::ClientRequest, "thread/revert", revertId,
       Value::Object{{"threadId", Value("history-mutation")},
                     {"beforeTurnId", Value("turn-2")}}});
  static_cast<void>(updater.apply(
      {DecodedMessageKind::ServerNotification, "item/completed", std::nullopt,
       Value::Object{
           {"threadId", Value("history-mutation")},
           {"turnId", Value("turn-2")},
           {"completedAtMs", Value(std::uint64_t{110})},
           {"item", Value(Value::Object{{"id", Value("post-revert-request")},
                                        {"type", Value("agentMessage")}})}}}));
  NodeRef postRevertRequest;
  {
    auto read = graph.tryRead();
    postRevertRequest =
        findItem(*read, "history-mutation", "turn-2", "post-revert-request");
  }
  const ApplyResult reverted = updater.apply(
      {DecodedMessageKind::ClientResult, "thread/revert", revertId,
       Value::Object{
           {"thread", Value(Value::Object{{"id", Value("history-mutation")},
                                          {"turns", Value(Value::Array{})}})},
           {"turnsBackwardsCursor", Value("retained-prefix-cursor")},
           {"itemsBackwardsCursor", Value("retained-items-cursor")}},
       revertRequest.primary});
  {
    auto read = graph.tryRead();
    const NodeRef threadNode =
        read->find({NodeKind::Thread, "history-mutation"});
    const auto state = threadNode ? read->state(threadNode) : nullptr;
    require(threadNode && postRevertRequest && read->children(threadNode) == std::vector<NodeRef>{firstTurn} &&
                read->find(firstTurn->id()) == firstTurn && !read->find(secondTurn->id()) && !read->live(removedTurn) &&
                !read->live(removedItem) && !read->live(removedRetainedTurnItem) && !read->find(postRevertRequest->id()) &&
                read->live(firstTurn) && !read->live(secondTurn) && !read->live(postRevertRequest) &&
                std::ranges::find(reverted.change.removed, postRevertRequest) != reverted.change.removed.end() &&
                field(state, "historyHasMore") && field(state, "historyHasMore")->asBool() && *field(state, "historyHasMore")->asBool() &&
                field(state, "historyNextCursor") && field(state, "historyNextCursor")->asString() &&
                *field(state, "historyNextCursor")->asString() == "retained-prefix-cursor" && field(state, "itemsHistoryBackwardsCursor") &&
                field(state, "itemsHistoryBackwardsCursor")->asString() &&
                *field(state, "itemsHistoryBackwardsCursor")->asString() == "retained-items-cursor",
            "successful paginated revert retires the inclusive suffix, retains "
            "the exact cached prefix identity and exposes authoritative reload cursors");
  }
}

void revertBoundariesFenceOldHistoryAndCoalesceNotifications() {
    for (int boundary = 1; boundary <= 3; ++boundary) {
        for (bool notificationFirst : {false, true}) {
            NodeGraph graph;
            ProtocolUpdater updater(graph);
            Value::Array turns;
            for (int index = 1; index <= 3; ++index) {
                turns.emplace_back(Value::Object{
                    {"id", Value("t" + std::to_string(index))}, {"status", Value("completed")}, {"items", Value(Value::Array{})}});
            }
            static_cast<void>(updater.apply({DecodedMessageKind::ServerNotification,
                                             "thread/started",
                                             {},
                                             {{"thread", Value(Value::Object{{"id", Value("cut")}, {"turns", Value(turns)}})}}}));
            const auto old = updater.apply(
                {DecodedMessageKind::ClientRequest, "thread/turns/list", ProtocolRequestId("old"), {{"threadId", Value("cut")}}});
            const auto request = updater.apply({DecodedMessageKind::ClientRequest,
                                                "thread/revert",
                                                ProtocolRequestId("cut"),
                                                {{"threadId", Value("cut")}, {"beforeTurnId", Value("t" + std::to_string(boundary))}}});
            if (notificationFirst) {
                static_cast<void>(
                    updater.apply({DecodedMessageKind::ServerNotification, "thread/reverted", {}, {{"threadId", Value("cut")}}}));
            }
            static_cast<void>(updater.apply({DecodedMessageKind::ClientResult,
                                             "thread/revert",
                                             ProtocolRequestId("cut"),
                                             {{"thread", Value(Value::Object{{"id", Value("cut")}, {"turns", Value(Value::Array{})}})},
                                              {"turnsBackwardsCursor", Value(boundary == 1 ? "" : "prefix")}},
                                             request.primary}));
            const auto duplicate = updater.apply({DecodedMessageKind::ClientResult,
                                                  "thread/revert",
                                                  ProtocolRequestId("cut"),
                                                  {{"thread", Value::Object{{"id", "cut"}, {"turns", Value::Array{}}}}},
                                                  request.primary});
            require(!duplicate.primary, "a duplicate result cannot consume or mutate the history operation twice");
            const auto page = updater.apply({DecodedMessageKind::ClientRequest,
                                             "thread/turns/list",
                                             ProtocolRequestId("new"),
                                             {{"threadId", Value("cut")}, {"cursor", Value("prefix")}}});
            if (!notificationFirst) {
                static_cast<void>(
                    updater.apply({DecodedMessageKind::ServerNotification, "thread/reverted", {}, {{"threadId", Value("cut")}}}));
            }
            static_cast<void>(updater.apply({DecodedMessageKind::ClientResult,
                                             "thread/turns/list",
                                             ProtocolRequestId("old"),
                                             {{"threadId", Value("cut")}, {"data", Value(turns)}},
                                             old.primary}));
            {
                auto read = graph.tryRead();
                const auto thread = read->find({NodeKind::Thread, "cut"});
                require(read->childCount(thread) == static_cast<std::size_t>(boundary - 1),
                        "first/middle/last removal is inclusive and old pages cannot resurrect turns");
                require(!read->live(request.primary) && read->live(page.primary),
                        "both notification orders settle one mutation without cancelling its replacement page");
                require(!boolFromValue(valueMember(*read->state(thread), "historyStale")),
                        "own notification and result converge without a redundant invalidation");
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--performance") {
        longStreamingDeltasStayBoundedInStateAndCost();
        largeThreadDeletionIsNearLinear();
        smallHistoryPagesIgnoreUnrelatedGraphCardinality();
    } else {
        catalogIsComplete();
        groupedListsPreserveInterveningAssignments();
        everyKnownMethodDispatches();
        nestedEntitiesAndStreamsStayCurrent();
        streamedTextIsBoundedAndReportsOmission();
        activeTurnRelationTracksLifecycle();
        effectiveThreadSettingsConvergeAcrossWireShapes();
        threadItemPagesMaintainScopedContainmentAndOrder();
        scopedProviderIdentityCannotCrossParents();
        rootOrderAndThreadHierarchyAreExplicit();
        inspectorIndexFollowsProtocolIngestionOrder();
        agentChildAggregatesTrackEveryReferencingItem();
        metadataOnlyReadsAndSparseListsPreserveThreadState();
        forkRelationsFollowTheCurrentSource();
        semanticDeltasAndHydratedOrderStayCurrent();
        realtimeNotificationsMaintainOneCurrentSession();
        hookRunsKeepNestedIdentityAndCurrentOwnership();
        graphRelationsInvalidationAndIncarnationsAreExplicit();
        promptMaterializationDoesNotAcknowledgeDelivery();
        steeringMaterializationKeepsProviderOrderAndVisualIdentity();
        providerReplacementDerivesRootFromProviderOrder();
        providerReplacementKeepsOnlyAnExplicitLocalRootFallback();
        turnRootsAndPagedHistoryStayExplicit();
        resultsAndListsCorrelate();
        lateResultsCannotRecreateDeletedTargets();
        exactRequestTargetsOverridePayloadAddressingAndLifetime();
        accountFacetsConvergeAndRateLimitPatchesStaySparse();
        successfulRefreshesRetireInvalidationsAndConfigWritesInvalidate();
        workspaceConfigReadsRejectOlderResults();
        catalogResultsMaterializeNaturalEntityKinds();
        specializedNotificationFamiliesKeepCurrentSemantics();
        reusedWireIdsRequireExactCurrentNodes();
        keyedRuntimeNotificationsKeepIndependentCurrentState();
        turnErrorsUpdateAddressedStateWithoutLosingTheNotice();
        mcpServerNotificationsKeepCanonicalScope();
        interactionsAndRemovalKeepLifetime();
        unknownAndNeutralAreIsolated();
        lifecycleFactsAndRemovalPreserveThreadHierarchy();
        childReadCannotEraseSpawnOwnershipOrDisplaceRoot();
        deletionUnlinksWholeGraph();
        correlatedThreadReadsPreserveOnlyInterveningLiveState();
        chosenNameOverlaySurvivesUntilMatchingAcknowledgement();
        authoritativeReplacementRetiresItemsAndPreservesLocalTail();
        revertReplacesAuthoritativeHistory();
        revertBoundariesFenceOldHistoryAndCoalesceNotifications();
    }

    if (failures != 0) {
        std::cerr << failures << " nodegraph protocol assertion(s) failed\n";
    } else {
        std::cout << "codexui protocol updater tests passed\n";
    }

    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
