// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/ClientRuntime.h"
#include "codex/Configuration.h"
#include "codex/NodeGraphJson.h"
#include "codex/nodegraph/EventFd.h"
#include "codex/nodegraph/Messages.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ProtocolCatalog.h"
#include "codex/nodegraph/ProtocolUpdater.h"
#include "codex/nodegraph/ThreadChannels.h"
#include "codex/nodegraph/Value.h"
#include "codex/ui/NodeGraphUiAdapter.h"
#include "codex/ui/UiViewState.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <compare>
#include <core/SNodeC.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <ranges>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <utils/Config.h>
#include <variant>
#include <vector>

namespace codexui::codex {
    namespace {

        using namespace std::chrono_literals;
        using namespace nodegraph;

        nlohmann::json subscriptionFixtures() {
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/thread-subscriptions.json");

            return nlohmann::json::parse(input);
        }

        int failures = 0;

        Value::Object userInputSubmission(std::string questionId, std::string answer) {
            return {{"choice", Value("submit")},
                    {"input",
                     Value(Value::Object{
                         {std::move(questionId), Value(Value::Object{{"answers", Value(Value::Array{Value(std::move(answer))})}})}})}};
        }

        nlohmann::json userInputQuestions(std::string id) {
            return nlohmann::json::array({{{"id", std::move(id)}, {"question", "Provide a value"}, {"options", nullptr}}});
        }

        void expect(bool condition, std::string_view message) {
            if (condition)
                return;
            ++failures;
            std::cerr << "FAILED: " << message << '\n';
        }

        class UnixBridge final {
        public:
            explicit UnixBridge(std::string_view suffix = {}) {
                path_ = std::filesystem::temp_directory_path().string() + "/bridge-" + std::to_string(static_cast<long long>(::getpid())) +
                        std::string(suffix) + ".sock";
                static_cast<void>(::unlink(path_.c_str()));
                listener_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                if (listener_ < 0)
                    return;

                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                if (path_.size() >= sizeof(address.sun_path)) {
                    static_cast<void>(::close(listener_));
                    listener_ = -1;
                    return;
                }
                std::memcpy(address.sun_path, path_.c_str(), path_.size() + 1U);
                if (::bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener_, 1) != 0) {
                    static_cast<void>(::close(listener_));
                    listener_ = -1;
                }
            }

            ~UnixBridge() {
                if (client_ >= 0)
                    static_cast<void>(::close(client_));
                if (listener_ >= 0)
                    static_cast<void>(::close(listener_));
                static_cast<void>(::unlink(path_.c_str()));
            }

            UnixBridge(const UnixBridge&) = delete;
            UnixBridge& operator=(const UnixBridge&) = delete;

            [[nodiscard]] bool valid() const noexcept {
                return listener_ >= 0;
            }
            [[nodiscard]] const std::string& path() const noexcept {
                return path_;
            }

            bool acceptClient(std::chrono::milliseconds timeout = 5s) {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                while (std::chrono::steady_clock::now() < deadline) {
                    pollfd event{listener_, POLLIN, 0};
                    const int ready = ::poll(&event, 1, 20);
                    if (ready < 0 && errno == EINTR)
                        continue;
                    if (ready <= 0)
                        continue;
                    const int incoming = ::accept4(listener_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (incoming >= 0) {
                        if (client_ >= 0)
                            static_cast<void>(::close(client_));
                        client_ = incoming;
                        buffered_.clear();
                        nextSequence_ = 4;
                        return true;
                    }
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                        return false;
                }
                return false;
            }

            bool peerClosed() const {
                char byte;
                return client_ >= 0 && ::recv(client_, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
            }

            bool send(nlohmann::json message, std::chrono::milliseconds timeout = 2s) {
                std::string encoded = message.dump();
                encoded.push_back('\n');
                std::size_t offset = 0;
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                while (offset < encoded.size() && std::chrono::steady_clock::now() < deadline) {
                    const ssize_t written = ::write(client_, encoded.data() + offset, encoded.size() - offset);
                    if (written > 0) {
                        offset += static_cast<std::size_t>(written);
                        continue;
                    }
                    if (written < 0 && errno == EINTR)
                        continue;
                    if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                        return false;
                    pollfd event{client_, POLLOUT, 0};
                    static_cast<void>(::poll(&event, 1, 10));
                }
                return offset == encoded.size();
            }

            std::optional<nlohmann::json> receive(std::chrono::milliseconds timeout = 2s) {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                while (std::chrono::steady_clock::now() < deadline) {
                    if (const std::size_t newline = buffered_.find('\n'); newline != std::string::npos) {
                        std::string line = buffered_.substr(0, newline);
                        buffered_.erase(0, newline + 1U);
                        try {
                            return nlohmann::json::parse(line);
                        } catch (...) {
                            return std::nullopt;
                        }
                    }

                    std::array<char, 16U * 1024U> incoming{};
                    const ssize_t received = ::read(client_, incoming.data(), incoming.size());
                    if (received > 0) {
                        buffered_.append(incoming.data(), static_cast<std::size_t>(received));
                        continue;
                    }
                    if (received == 0)
                        return std::nullopt;
                    if (errno == EINTR)
                        continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK)
                        return std::nullopt;
                    pollfd event{client_, POLLIN, 0};
                    static_cast<void>(::poll(&event, 1, 10));
                }
                return std::nullopt;
            }

            std::optional<nlohmann::json> receiveAppServer(std::chrono::milliseconds timeout = 2s) {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                while (std::chrono::steady_clock::now() < deadline) {
                    const auto remaining =
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                    std::optional<nlohmann::json> envelope = receive(remaining);
                    if (!envelope)
                        return std::nullopt;
                    if (envelope->value("kind", std::string{}) == "appserver" && envelope->contains("payload"))
                        return envelope->at("payload");
                }
                return std::nullopt;
            }

            bool reply(const nlohmann::json& request, nlohmann::json result) {
                return send({{"kind", "appserver"},
                             {"connectionId", "runtime-test"},
                             {"role", "controller"},
                             {"seq", nextSequence_++},
                             {"payload", {{"jsonrpc", "2.0"}, {"id", request.at("id")}, {"result", std::move(result)}}}});
            }

            bool replyError(const nlohmann::json& request, int code, std::string message) {
                return send(
                    {{"kind", "appserver"},
                     {"connectionId", "runtime-test"},
                     {"role", "controller"},
                     {"seq", nextSequence_++},
                     {"payload",
                      {{"jsonrpc", "2.0"}, {"id", request.at("id")}, {"error", {{"code", code}, {"message", std::move(message)}}}}}});
            }

            bool appServerRequest(std::string id, std::string method, nlohmann::json parameters, std::string role = "controller") {
                return send(
                    {{"kind", "appserver"},
                     {"connectionId", "runtime-test"},
                     {"role", std::move(role)},
                     {"seq", nextSequence_++},
                     {"payload",
                      {{"jsonrpc", "2.0"}, {"id", std::move(id)}, {"method", std::move(method)}, {"params", std::move(parameters)}}}});
            }

            bool appServerNotification(std::string method, nlohmann::json parameters, std::int64_t emittedAtMs = 1234567890123) {
                return send({{"kind", "appserver"},
                             {"connectionId", "runtime-test"},
                             {"role", "controller"},
                             {"seq", nextSequence_++},
                             {"payload",
                              {{"jsonrpc", "2.0"},
                               {"method", std::move(method)},
                               {"emittedAtMs", emittedAtMs},
                               {"params", std::move(parameters)}}}});
            }

            bool setController(std::string controllerConnectionId) {
                // A handover changes authority on the existing connection. Only registration sends "opened".
                return send({{"kind", "bridge.controller"},
                             {"controllerConnectionId", std::move(controllerConnectionId)},
                             {"seq", nextSequence_++}});
            }

            bool setProviderGeneration(std::uint64_t generation) {
                return send(
                    {{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", generation}, {"seq", nextSequence_++}});
            }

        private:
            std::string path_;
            int listener_ = -1;
            int client_ = -1;
            std::uint64_t nextSequence_ = 4;
            std::string buffered_;
        };

        class RunningRuntime final {
        public:
            explicit RunningRuntime(Configuration& configuration)
                : configuration_(configuration) {
            }

            ~RunningRuntime() {
                stop();
            }

            RunningRuntime(const RunningRuntime&) = delete;
            RunningRuntime& operator=(const RunningRuntime&) = delete;

            void start() {
                worker_ = std::thread([this] {
                    result_.store(runClientRuntime(configuration_, graph_, channels_, false), std::memory_order_release);
                });
            }

            void stop() {
                if (!worker_.joinable())
                    return;
                ShutdownRequest shutdown;
                for (int attempt = 0; attempt != 1000; ++attempt) {
                    if (messageAdmitted(channels_.sendShutdown(shutdown)))
                        break;
                    std::this_thread::sleep_for(1ms);
                }
                worker_.join();
            }

            NodeGraph& graph() noexcept {
                return graph_;
            }
            ThreadChannels& channels() noexcept {
                return channels_;
            }

            std::optional<std::chrono::nanoseconds> workerCpuTime() {
                if (!worker_.joinable())
                    return std::nullopt;
                clockid_t clock{};
                if (::pthread_getcpuclockid(worker_.native_handle(), &clock) != 0)
                    return std::nullopt;
                timespec value{};
                if (::clock_gettime(clock, &value) != 0)
                    return std::nullopt;
                return std::chrono::seconds(value.tv_sec) + std::chrono::nanoseconds(value.tv_nsec);
            }

            void drainNotifications() {
                static_cast<void>(channels_.drainWorkerToQtWake());
                WorkerToQtMessage message;
                while (channels_.tryReceiveForQt(message))
                    message = WorkerStopped{};
            }

            std::vector<ProtocolDiagnostic> takeProtocolDiagnostics() {
                std::vector<ProtocolDiagnostic> diagnostics;
                static_cast<void>(channels_.drainWorkerToQtWake());
                WorkerToQtMessage message;
                while (channels_.tryReceiveForQt(message)) {
                    if (ProtocolDiagnostic* diagnostic = std::get_if<ProtocolDiagnostic>(&message)) {
                        if (diagnostic->diagnosticBatch.empty()) {
                            diagnostics.emplace_back(std::move(*diagnostic));
                        } else {
                            for (Value::Object& details : diagnostic->diagnosticBatch)
                                diagnostics.push_back({std::move(details), {}});
                        }
                    }
                    message = WorkerStopped{};
                }
                return diagnostics;
            }

        private:
            Configuration& configuration_;
            NodeGraph graph_;
            ThreadChannels channels_;
            std::thread worker_;
            std::atomic<int> result_{-1};
        };

        template <typename Predicate>
        bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout = 2s) {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (std::chrono::steady_clock::now() < deadline) {
                if (predicate())
                    return true;
                std::this_thread::sleep_for(2ms);
            }
            return predicate();
        }

        NodeRef findNode(NodeGraph& graph, NodeId id) {
            NodeRef found;
            static_cast<void>(waitUntil([&] {
                std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
                if (!read)
                    return false;
                found = read->find(id);
                return static_cast<bool>(found);
            }));
            return found;
        }

        bool waitForRetiredNode(NodeGraph& graph, const NodeId& id) {
            return waitUntil([&] {
                std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
                bool retired = false;
                if (read && !read->find(id)) {
                    for (std::size_t index = 0; index < read->retiredCount() && !retired; ++index) {
                        const NodeRef node = read->retiredAt(index);
                        retired = node && node->id() == id;
                    }
                }
                return retired;
            });
        }

        bool operationPending(NodeGraph& graph, const nlohmann::json& requestId) {
            const ProtocolRequestId id = requestIdFromJson(requestId);
            std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
            if (!read)
                return false;
            const NodeRef operation = read->find({NodeKind::Operation, id.canonical()});
            return operation && read->state(operation)->status == NodeStatus::Pending;
        }

        bool operationTargets(NodeGraph& graph, const nlohmann::json& requestId, const NodeRef& target) {
            const ProtocolRequestId id = requestIdFromJson(requestId);
            std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
            if (!read)
                return false;
            const NodeRef operation = read->find({NodeKind::Operation, id.canonical()});
            return operation && read->related(target, RelationKind::PendingOperation) == std::vector<NodeRef>{operation};
        }

        bool operationRetired(NodeGraph& graph, const nlohmann::json& requestId) {
            const ProtocolRequestId id = requestIdFromJson(requestId);
            std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
            return read && !read->find({NodeKind::Operation, id.canonical()});
        }

        bool interactionRetired(NodeGraph& graph, const NodeRef& interaction) {
            if (!interaction)
                return false;
            std::optional<NodeGraph::ReadAccess> read = graph.tryRead();
            if (!read || read->find(interaction->id()))
                return false;
            for (std::size_t index = 0; index < read->retiredCount(); ++index)
                if (read->retiredAt(index) == interaction)
                    return true;
            return false;
        }

        bool sendAction(ThreadChannels& channels, NodeAction action) {
            return messageAdmitted(channels.sendNodeAction(action));
        }

        bool sendAction(ThreadChannels& channels, RuntimeAction action) {
            return messageAdmitted(channels.sendRuntimeAction(action));
        }

        nlohmann::json listedThread() {
            return {{"id", "runtime-thread"},
                    {"name", "Runtime dispatch"},
                    {"status", "idle"},
                    {"historyMode", "legacy"},
                    {"createdAt", 1},
                    {"updatedAt", 2},
                    {"turns", nlohmann::json::array()}};
        }

        bool rejectedAutomaticCurrentTimeResponseIsTerminal(UnixBridge& bridge, RunningRuntime& runtime) {
            constexpr std::string_view RequestId = "clock-before-identity";
            if (!bridge.appServerRequest(std::string(RequestId), "currentTime/read", {{"threadId", "pre-identity-thread"}}))
                return false;

            // The transport is attached, but CodexBridge has not received its
            // bridge.connection identity yet. Its sender therefore deterministically
            // rejects the automatic response without disconnecting the worker.
            const NodeId interactionId{NodeKind::Interaction, ProtocolRequestId(std::string(RequestId)).canonical()};
            const bool terminal = waitForRetiredNode(runtime.graph(), interactionId);
            return terminal && !bridge.receiveAppServer(100ms);
        }

        bool establishProvider(UnixBridge& bridge, RunningRuntime& runtime) {
            RuntimeAction configure;
            configure.kind = RuntimeActionKind::ConfigureConnection;
            configure.payload = {{"transport", Value("unix")}, {"path", Value(bridge.path())}};
            if (!sendAction(runtime.channels(), std::move(configure)))
                return false;
            if (!bridge.acceptClient())
                return false;

            expect(rejectedAutomaticCurrentTimeResponseIsTerminal(bridge, runtime),
                   "a rejected automatic current-time response retires its interaction "
                   "instead of exposing an unresolvable UI action");

            if (!bridge.send({{"kind", "bridge.connection"},
                              {"event", "opened"},
                              {"connectionId", "runtime-test"},
                              {"role", "controller"},
                              {"seq", 1}}) ||
                !bridge.send({{"kind", "bridge.controller"}, {"controllerConnectionId", "runtime-test"}, {"seq", 2}}) ||
                !bridge.send({{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 1}, {"seq", 3}}))
                return false;

            std::unordered_map<std::string, std::size_t> methods;
            for (int count = 0; count != 10; ++count) {
                std::optional<nlohmann::json> request = bridge.receiveAppServer();
                if (!request || !request->contains("id"))
                    return false;
                const std::string method = request->value("method", std::string{});
                ++methods[method];
                nlohmann::json result{{"data", nlohmann::json::array()}};
                if (method == "account/usage/read")
                    result = {{"summary", {{"lifetimeTokens", 12000}}}};
                if (method == "config/read") {
                    expect(request->at("params") == nlohmann::json{{"includeLayers", false}},
                           "provider hydration requests configuration without layers or a workspace override");
                    result = {{"config", {{"model", "configured-model"}, {"model_reasoning_effort", "high"}}},
                              {"origins", nlohmann::json::object()}};
                }
                if (method == "thread/list") {
                    const bool firstThreadPage = methods[method] == 1;
                    expect(request->at("params").value("sortKey", std::string{}) == "recency_at" &&
                               request->at("params").value("sortDirection", std::string{}) == "desc" &&
                               request->at("params").value("limit", 0) == 100 &&
                               request->at("params").value("useStateDbOnly", false) == firstThreadPage,
                           "initial thread hydration requests a fast DB page followed by "
                           "the repair page");
                    result["data"].push_back(listedThread());
                    result["nextCursor"] = nullptr;
                }
                if (method == "thread/read") {
                    expect(request->at("params").value("includeTurns", true) == false,
                           "startup lineage discovery excludes conversation turns");
                    auto metadata = listedThread();
                    metadata["forkedFromId"] = nullptr;
                    metadata["parentThreadId"] = nullptr;
                    result = {{"thread", metadata}};
                }
                if (!bridge.reply(*request, std::move(result)))
                    return false;
            }
            return methods == std::unordered_map<std::string, std::size_t>{{"thread/list", 2},
                                                                           {"thread/read", 1},
                                                                           {"project/list", 1},
                                                                           {"threadSection/list", 1},
                                                                           {"model/list", 1},
                                                                           {"permissionProfile/list", 1},
                                                                           {"mcpServerStatus/list", 1},
                                                                           {"account/usage/read", 1},
                                                                           {"config/read", 1}} &&
                   static_cast<bool>(findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"}));
        }

        void replyAccountUsage(UnixBridge& bridge) {
            const auto request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "account/usage/read", "turn completion refreshes account usage");
            if (request)
                expect(bridge.reply(*request, {{"summary", {{"lifetimeTokens", 12000}}}}),
                       "account usage snapshot is returned without sending a prompt");
        }

        void accountUsageRefreshIsCoalescedAndAccountScoped(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto hasUsage = [&](std::optional<std::int64_t> expected, NodeStatus status) {
                auto read = runtime.graph().tryRead();
                if (!read)
                    return false;
                const auto node = read->find({NodeKind::Account, "account/usage/read"});
                if (!node || read->state(node)->status != status)
                    return false;
                const auto* value = valueMember(*read->state(node), "summary");
                const auto* summary = value ? value->asObject() : nullptr;
                return (summary ? signedIntegerFromValue(valueMember(*summary, "lifetimeTokens")) : std::nullopt) == expected;
            };
            expect(waitUntil([&] {
                       return hasUsage(12000, NodeStatus::Completed);
                   }),
                   "startup retrieves account usage without a prompt");
            expect(bridge.appServerNotification("account/updated", {{"authMode", "chatgpt"}}),
                   "account change requests a fresh usage snapshot");
            const auto old = bridge.receiveAppServer();
            expect(old && old->value("method", "") == "account/usage/read", "account usage refresh uses the dedicated read endpoint");
            expect(bridge.appServerNotification("account/updated", {{"authMode", "apiKey"}}) &&
                       bridge.appServerNotification("account/updated", {{"authMode", "apiKey"}}),
                   "overlapping account changes reach the worker");
            expect(!bridge.receiveAppServer(100ms), "overlapping refreshes share one in-flight read");
            if (old)
                expect(bridge.reply(*old, {{"summary", {{"lifetimeTokens", 999999}}}}),
                       "an old-account response arrives after the account changed");
            const auto followup = bridge.receiveAppServer();
            expect(followup && followup->value("method", "") == "account/usage/read", "overlapping refreshes produce one follow-up read");
            if (followup)
                expect(bridge.replyError(*followup, -32600, "account usage unsupported"), "an unsupported account reports its usage error");
            expect(waitUntil([&] {
                       return hasUsage(std::nullopt, NodeStatus::Failed);
                   }),
                   "unsupported usage stays unknown and never displays the previous account total");
            expect(!bridge.receiveAppServer(100ms), "unsupported usage does not start a retry loop");
            expect(bridge.appServerNotification("account/updated", {{"authMode", "chatgpt"}}),
                   "supported authentication can refresh usage again");
            replyAccountUsage(bridge);
            expect(waitUntil([&] {
                       return hasUsage(12000, NodeStatus::Completed);
                   }),
                   "successful authentication recovers the account usage snapshot");
        }

        std::string diagnosticField(const ProtocolDiagnostic& effect, std::string_view key) {
            const auto found = effect.details.find(key);
            if (found == effect.details.end() || !found->second.asString())
                return {};
            return *found->second.asString();
        }

        void protocolDiagnosticsPreserveMetadataWithoutPayloads(UnixBridge& bridge, RunningRuntime& runtime) {
            const std::vector<ProtocolDiagnostic> initialDiagnostics = runtime.takeProtocolDiagnostics();
            expect(std::ranges::any_of(initialDiagnostics,
                                       [](const ProtocolDiagnostic& effect) {
                                           return diagnosticField(effect, "subject") == "connection.lifecycle";
                                       }) &&
                       std::ranges::any_of(initialDiagnostics,
                                           [](const ProtocolDiagnostic& effect) {
                                               return diagnosticField(effect, "subject") == "connection.provider" &&
                                                      diagnosticField(effect, "authority") == "replace";
                                           }),
                   "transport lifecycle and bridge provider diagnostics remain visible");
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            if (!thread)
                return;

            NodeAction rename{thread, NodeActionKind::Rename};
            rename.payload = {{"name", Value("authored-name-must-not-appear")}};
            expect(sendAction(runtime.channels(), std::move(rename)), "diagnostic rename enters the typed mailbox");
            const std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/name/set",
                   "diagnostic fixture receives the direct request");
            if (!request)
                return;
            expect(bridge.replyError(*request, -32041, "rename rejected safely"), "diagnostic fixture receives a benign JSON-RPC error");

            std::vector<ProtocolDiagnostic> diagnostics;
            expect(waitUntil([&] {
                       std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                       diagnostics.insert(diagnostics.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                       return std::ranges::any_of(diagnostics, [](const ProtocolDiagnostic& effect) {
                           return diagnosticField(effect, "direction") == "client error" &&
                                  diagnosticField(effect, "subject") == "thread/name/set";
                       });
                   }),
                   "request and response diagnostics cross the typed worker queue");

            const ProtocolDiagnostic* sent = nullptr;
            const ProtocolDiagnostic* failed = nullptr;
            for (const ProtocolDiagnostic& effect : diagnostics) {
                if (diagnosticField(effect, "subject") != "thread/name/set")
                    continue;
                if (diagnosticField(effect, "direction") == "client request")
                    sent = &effect;
                if (diagnosticField(effect, "direction") == "client error")
                    failed = &effect;
            }
            expect(sent && failed && diagnosticField(*sent, "source") == "CodexUI" && diagnosticField(*sent, "authority") == "none" &&
                       diagnosticField(*sent, "threadId") == "runtime-thread" && diagnosticField(*failed, "source") == "app-server" &&
                       diagnosticField(*failed, "authority") == "none" && diagnosticField(*failed, "threadId") == "runtime-thread" &&
                       diagnosticField(*failed, "outcome") == "ERROR" && diagnosticField(*failed, "errorCategory") == "json-rpc" &&
                       diagnosticField(*failed, "errorCode") == "-32041" && diagnosticField(*failed, "error") == "rename rejected safely" &&
                       diagnosticField(*sent, "correlation") == diagnosticField(*failed, "correlation"),
                   "diagnostics preserve direction, source, semantic authority, scope, "
                   "correlation, and safe errors");

            for (const ProtocolDiagnostic& effect : diagnostics) {
                const std::string rendered =
                    diagnosticField(effect, "subject") + diagnosticField(effect, "error") + diagnosticField(effect, "threadId");
                expect(rendered.find("authored-name-must-not-appear") == std::string::npos,
                       "diagnostics never copy an authored request payload");
            }

            RuntimeAction refresh{RuntimeActionKind::RefreshThreads};
            expect(sendAction(runtime.channels(), std::move(refresh)), "secret-error fixture enters the typed mailbox");
            const std::optional<nlohmann::json> secretRequest = bridge.receiveAppServer();
            expect(secretRequest && secretRequest->value("method", std::string{}) == "thread/list",
                   "secret-error fixture receives the direct request");
            if (secretRequest) {
                expect(secretRequest->at("params").value("useStateDbOnly", false),
                       "the foreground diagnostic request uses the fast DB path");
                expect(bridge.replyError(*secretRequest, -32042, "Bearer sk-runtime-secret eyJabc.def.ghi"),
                       "secret-shaped error reaches the runtime");
                std::vector<ProtocolDiagnostic> secretDiagnostics;
                expect(waitUntil([&] {
                           std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                           secretDiagnostics.insert(
                               secretDiagnostics.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                           return std::ranges::any_of(secretDiagnostics, [](const ProtocolDiagnostic& effect) {
                               return diagnosticField(effect, "direction") == "client error" &&
                                      diagnosticField(effect, "subject") == "thread/list";
                           });
                       }),
                       "secret-shaped error produces bounded metadata");
                bool redactedSecretError = false;
                for (const ProtocolDiagnostic& effect : secretDiagnostics) {
                    if (diagnosticField(effect, "subject") != "thread/list" || diagnosticField(effect, "direction") != "client error")
                        continue;
                    redactedSecretError = diagnosticField(effect, "error") == "[redacted error detail]";
                }
                expect(redactedSecretError, "credential-shaped protocol error detail is redacted");
                const std::optional<nlohmann::json> repairRequest = bridge.receiveAppServer();
                expect(repairRequest && repairRequest->value("method", std::string{}) == "thread/list" &&
                           !repairRequest->at("params").value("useStateDbOnly", true),
                       "a failed fast DB request still falls back to repair scanning");
                if (repairRequest)
                    expect(bridge.reply(*repairRequest, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                           "repair fallback completes after the fast-path failure");
            }

            const auto readAuthority = [&](bool insertInterveningFrame) {
                runtime.drainNotifications();
                NodeAction reload{thread, NodeActionKind::Reload};
                expect(sendAction(runtime.channels(), std::move(reload)), "paginated diagnostic reload enters the typed mailbox");
                const std::optional<nlohmann::json> resumeRequest = bridge.receiveAppServer();
                expect(resumeRequest && resumeRequest->value("method", std::string{}) == "thread/resume" &&
                           resumeRequest->at("params").value("excludeTurns", false),
                       "diagnostic reload establishes metadata-only live state first");
                if (!resumeRequest)
                    return std::string{};
                expect(bridge.reply(*resumeRequest, nlohmann::json::object()), "metadata-only settings refresh response is delivered");
                const std::optional<nlohmann::json> readRequest = bridge.receiveAppServer();
                expect(readRequest && readRequest->value("method", std::string{}) == "thread/turns/list",
                       "diagnostic reload pages history after metadata resume");
                if (!readRequest)
                    return std::string{};
                expect(readRequest->at("params").value("itemsView", std::string{}) == "summary",
                       "thread hydration separates bounded turn summaries from items");
                if (insertInterveningFrame) {
                    expect(bridge.appServerNotification("thread/name/updated",
                                                        {{"threadId", "runtime-thread"}, {"name", "Changed while pagination was pending"}}),
                           "intervening provider delta is delivered before pagination");
                }
                expect(bridge.reply(*readRequest, {{"data", listedThread().at("turns")}, {"nextCursor", nullptr}}),
                       "turn summary diagnostic response is delivered");

                const ProtocolRequestId readOperation = requestIdFromJson(readRequest->at("id"));
                expect(waitUntil([&] {
                           const std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           if (!read)
                               return false;
                           const NodeRef current = read->find({NodeKind::Thread, "runtime-thread"});
                           if (!current)
                               return false;
                           const auto state = read->state(current);
                           return !read->find({NodeKind::Operation, readOperation.canonical()}) &&
                                  exactStringFromValue(valueMember(*state, "hydrationState")) == "ready" &&
                                  !valueMember(*state, "hydrationError");
                       }),
                       "the exact bridge turn page retires its Operation and makes the "
                       "same thread ready without a synthetic failure");

                std::string authority;
                expect(waitUntil([&] {
                           for (ProtocolDiagnostic& effect : runtime.takeProtocolDiagnostics()) {
                               if (diagnosticField(effect, "direction") == "client result" &&
                                   diagnosticField(effect, "subject") == "thread/turns/list")
                                   authority = diagnosticField(effect, "authority");
                           }
                           return !authority.empty();
                       }),
                       "thread/turns/list result retains its diagnostic authority");
                return authority;
            };
            expect(readAuthority(true) == "merge", "an intervening provider frame retains paginated merge authority");
            expect(readAuthority(false) == "merge", "an immediately correlated page retains paginated merge authority");

            runtime.drainNotifications();
            expect(bridge.appServerNotification("skills/changed", nlohmann::json::object()),
                   "state-neutral catalog invalidation is delivered");
            expect(bridge.appServerNotification("thread/goal/cleared", {{"threadId", "runtime-thread"}}),
                   "authoritative removal notification is delivered");
            std::vector<ProtocolDiagnostic> notificationDiagnostics;
            expect(waitUntil([&] {
                       std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                       notificationDiagnostics.insert(
                           notificationDiagnostics.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                       return std::ranges::any_of(notificationDiagnostics,
                                                  [](const ProtocolDiagnostic& effect) {
                                                      return diagnosticField(effect, "subject") == "skills/changed";
                                                  }) &&
                              std::ranges::any_of(notificationDiagnostics, [](const ProtocolDiagnostic& effect) {
                                  return diagnosticField(effect, "subject") == "thread/goal/cleared";
                              });
                   }),
                   "notification diagnostics preserve semantic authority");
            const auto authorityFor = [&](std::string_view subject) {
                const auto found = std::ranges::find_if(notificationDiagnostics, [subject](const ProtocolDiagnostic& effect) {
                    return diagnosticField(effect, "subject") == subject;
                });
                return found == notificationDiagnostics.end() ? std::string{} : diagnosticField(*found, "authority");
            };
            for (const auto& diagnostic : notificationDiagnostics) {
                const auto emitted = signedIntegerFromValue(valueMember(diagnostic.details, "emittedAtMs"));
                const auto recorded = signedIntegerFromValue(valueMember(diagnostic.details, "recordedAtMs"));
                if (diagnosticField(diagnostic, "subject") == "skills/changed")
                    expect(emitted == 1234567890123 && recorded && *recorded != *emitted,
                           "server emission time and local boundary-record time remain "
                           "distinct");
            }
            expect(authorityFor("skills/changed") == "none" && authorityFor("thread/goal/cleared") == "remove",
                   "state-neutral and removal notifications remain distinguishable");

            runtime.drainNotifications();
            expect(bridge.appServerRequest("diagnostic-clock", "currentTime/read", {{"threadId", "runtime-thread"}}),
                   "reverse-request diagnostic fixture is delivered");
            const std::optional<nlohmann::json> automaticClockResponse = bridge.receiveAppServer();
            expect(automaticClockResponse && !automaticClockResponse->contains("method") &&
                       automaticClockResponse->value("id", std::string{}) == "diagnostic-clock",
                   "reverse-request diagnostic fixture consumes its automatic response");
            std::vector<ProtocolDiagnostic> reverseDiagnostics;
            expect(waitUntil([&] {
                       std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                       reverseDiagnostics.insert(
                           reverseDiagnostics.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                       return std::ranges::any_of(reverseDiagnostics, [](const ProtocolDiagnostic& effect) {
                           return diagnosticField(effect, "direction") == "server result" &&
                                  diagnosticField(effect, "correlation") == "diagnostic-clock";
                       });
                   }),
                   "reverse request and automatic response are both diagnosed");
            const ProtocolDiagnostic* reverseRequest = nullptr;
            const ProtocolDiagnostic* reverseResult = nullptr;
            for (const ProtocolDiagnostic& effect : reverseDiagnostics) {
                if (diagnosticField(effect, "correlation") != "diagnostic-clock")
                    continue;
                if (diagnosticField(effect, "direction") == "server request")
                    reverseRequest = &effect;
                if (diagnosticField(effect, "direction") == "server result")
                    reverseResult = &effect;
            }
            const auto* clockTimes = reverseResult ? valueMember(reverseResult->details, "timing") : nullptr;
            expect(clockTimes && clockTimes->asArray() && clockTimes->asArray()->size() == 1 &&
                       exactStringFromValue(clockTimes->asArray()->front().find("field")) == "currentTimeAt",
                   "client-reported clock response keeps its schema timestamp without "
                   "retaining other payload");
            expect(reverseRequest && reverseResult && diagnosticField(*reverseRequest, "authority") == "merge" &&
                       diagnosticField(*reverseResult, "authority") == "remove" &&
                       diagnosticField(*reverseRequest, "threadId") == "runtime-thread" &&
                       diagnosticField(*reverseRequest, "correlation") == diagnosticField(*reverseResult, "correlation"),
                   "reverse interaction diagnostics preserve scope and correlation");

            runtime.drainNotifications();
            constexpr std::string_view SensitiveRequestId = "failed:sk-sensitive-correlation";
            expect(bridge.appServerRequest(std::string(SensitiveRequestId), "currentTime/read", {{"threadId", "runtime-thread"}}),
                   "sensitive request-id diagnostic fixture is delivered");
            const std::optional<nlohmann::json> sensitiveClockResponse = bridge.receiveAppServer();
            expect(sensitiveClockResponse && !sensitiveClockResponse->contains("method") &&
                       sensitiveClockResponse->value("id", std::string{}) == SensitiveRequestId,
                   "sensitive request-id fixture consumes its automatic response");
            std::vector<ProtocolDiagnostic> sensitiveIdDiagnostics;
            expect(waitUntil([&] {
                       std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                       sensitiveIdDiagnostics.insert(
                           sensitiveIdDiagnostics.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                       return std::ranges::any_of(sensitiveIdDiagnostics, [](const ProtocolDiagnostic& effect) {
                           return diagnosticField(effect, "direction") == "server result" &&
                                  diagnosticField(effect, "correlation") == "<oversized-or-sensitive-id>";
                       });
                   }),
                   "sensitive request ids remain visible only as redacted chronology");
            for (const ProtocolDiagnostic& effect : sensitiveIdDiagnostics) {
                std::string visibleMetadata;
                for (const auto& [key, value] : effect.details) {
                    visibleMetadata += key;
                    if (value.asString())
                        visibleMetadata += *value.asString();
                }
                expect(visibleMetadata.find(SensitiveRequestId) == std::string::npos,
                       "sensitive request ids are neither retained nor correlated");
            }
            runtime.drainNotifications();
        }

        void directNodeActionsUseOneCorrelatedRequest(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "provider hydration creates action target");
            if (!thread)
                return;

            NodeAction missingName{thread, NodeActionKind::Rename};
            missingName.correlation = "missing-name-action";
            expect(sendAction(runtime.channels(), std::move(missingName)), "a missing-name rename can enter the typed mailbox");
            expect(!bridge.receiveAppServer(100ms), "worker validation blocks a missing rename name");

            NodeAction emptyName{thread, NodeActionKind::Rename};
            emptyName.payload = {{"name", Value(" \t\n")}};
            emptyName.correlation = "blank-name-action";
            expect(sendAction(runtime.channels(), std::move(emptyName)), "a blank-name rename can enter the typed mailbox");
            expect(!bridge.receiveAppServer(100ms), "worker validation blocks an empty rename name");
            std::vector<ProtocolDiagnostic> localRejections;
            expect(waitUntil([&] {
                       std::vector<ProtocolDiagnostic> batch = runtime.takeProtocolDiagnostics();
                       localRejections.insert(
                           localRejections.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                       return std::ranges::count_if(localRejections, [](const ProtocolDiagnostic& effect) {
                                  return diagnosticField(effect, "direction") == "local result" &&
                                         diagnosticField(effect, "subject") == "thread/name/set";
                              }) >= 2;
                   }),
                   "local validation failures reach the bounded Protocol chronology");
            const auto localRenameRejection = [&localRejections](std::string_view correlation) {
                return std::ranges::any_of(localRejections, [correlation](const ProtocolDiagnostic& effect) {
                    return diagnosticField(effect, "direction") == "local result" &&
                           diagnosticField(effect, "subject") == "thread/name/set" && diagnosticField(effect, "authority") == "none" &&
                           diagnosticField(effect, "outcome") == "ERROR" &&
                           diagnosticField(effect, "errorCategory") == "local-validation" &&
                           diagnosticField(effect, "correlation") == correlation &&
                           diagnosticField(effect, "threadId") == "runtime-thread" &&
                           diagnosticField(effect, "targetId") == "runtime-thread" &&
                           diagnosticField(effect, "error") == "A non-empty thread name is required";
                });
            };
            expect(localRenameRejection("missing-name-action") && localRenameRejection("blank-name-action"),
                   "local rejection diagnostics preserve action correlation and safe "
                   "error metadata without sending a wire operation");

            NodeAction rename{thread, NodeActionKind::Rename};
            rename.payload = {
                {"name", Value("Renamed once")}, {"turnId", Value("payload-decoy-turn")}, {"itemId", Value("payload-decoy-item")}};
            expect(sendAction(runtime.channels(), std::move(rename)), "rename action enters the worker mailbox");
            std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/name/set" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                       request->at("params").value("name", std::string{}) == "Renamed once",
                   "rename action emits one addressed CodexBridge request");
            if (!request)
                return;
            expect(waitUntil([&] {
                       return operationPending(runtime.graph(), request->at("id"));
                   }),
                   "emitted request has one pending graph correlation");
            expect(operationTargets(runtime.graph(), request->at("id"), thread),
                   "the operation retains the exact NodeRef selected by the UI action");
            {
                std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                const NodeId decoyTurn = scopedTurnNodeId("runtime-thread", "payload-decoy-turn");
                expect(read && !read->find(decoyTurn) && !read->find(scopedItemNodeId(decoyTurn, "payload-decoy-item")),
                       "payload identifiers cannot synthesize a replacement operation "
                       "target when an exact action target was supplied");
            }
            expect(!bridge.receiveAppServer(100ms), "non-idempotent rename is not dual-sent");
            expect(bridge.reply(*request, nlohmann::json::object()), "matching rename response is delivered");
            expect(waitUntil([&] {
                       return operationRetired(runtime.graph(), request->at("id"));
                   }),
                   "matching response retires the exact pending operation");

            NodeAction archive{thread, NodeActionKind::Archive};
            expect(sendAction(runtime.channels(), std::move(archive)), "archive action enters the worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/archive" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread",
                   "archive action emits one addressed CodexBridge request");
            if (request) {
                expect(!bridge.receiveAppServer(100ms), "non-idempotent archive is not dual-sent");
                expect(bridge.reply(*request, nlohmann::json::object()), "archive response is delivered");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), request->at("id"));
                       }),
                       "archive response correlates to and retires its operation");
            }
            runtime.drainNotifications();
        }

        void remainingUiCommandFamiliesUseExactWirePaths(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "remaining UI command coverage has a stable thread target");
            if (!thread)
                return;

            NodeRef wrongHistoryTarget;
            {
                auto write = runtime.graph().write();
                NodeState wrongTargetState;
                wrongTargetState.fields = {{"type", Value("agentMessage")}, {"threadId", Value("runtime-thread")}};
                wrongHistoryTarget = write.upsert({NodeKind::Item, "wrong-history-target"}, std::move(wrongTargetState));
                write.setField(thread, "historyNextCursor", Value("graph-history-cursor"));
                static_cast<void>(write.finish());
            }
            NodeAction wrongHistory{wrongHistoryTarget, NodeActionKind::LoadHistory};
            expect(sendAction(runtime.channels(), std::move(wrongHistory)), "a malformed history target reaches typed validation");
            expect(!bridge.receiveAppServer(100ms), "history loading rejects a non-Thread target before wire dispatch");

            NodeAction history{thread, NodeActionKind::LoadHistory};
            history.payload = {{"cursor", Value("payload-decoy-cursor")}, {"limit", Value(std::uint64_t{23})}};
            expect(sendAction(runtime.channels(), std::move(history)), "history paging enters the typed worker mailbox");
            std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/turns/list" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                       request->at("params").value("cursor", std::string{}) == "graph-history-cursor" &&
                       request->at("params").value("limit", 0) == 80 &&
                       request->at("params").value("sortDirection", std::string{}) == "desc" &&
                       request->at("params").value("itemsView", std::string{}) == "summary",
                   "Load More derives one scoped page from authoritative graph state");
            if (request) {
                expect(operationTargets(runtime.graph(), request->at("id"), thread), "history paging preserves its exact thread NodeRef");
                NodeAction duplicate{thread, NodeActionKind::LoadHistory};
                expect(sendAction(runtime.channels(), std::move(duplicate)), "a duplicate history action reaches the worker");
                expect(!bridge.receiveAppServer(100ms), "the live graph operation is the history single-flight gate");
                expect(bridge.replyError(*request, -32044, "temporary history failure"),
                       "history paging exposes a retryable provider failure");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), request->at("id"));
                       }),
                       "history paging failure retires its exact operation");

                NodeAction retry{thread, NodeActionKind::LoadHistory};
                retry.payload = {{"cursor", Value("different-decoy-cursor")}, {"limit", Value(std::uint64_t{7})}};
                expect(sendAction(runtime.channels(), std::move(retry)), "a failed history operation can be retried");
                request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "thread/turns/list" &&
                           request->at("params").value("cursor", std::string{}) == "graph-history-cursor" &&
                           request->at("params").value("limit", 0) == 80,
                       "history retry preserves the same authoritative page demand");
                if (request)
                    expect(
                        bridge.reply(*request,
                                     {{"data", nlohmann::json::array({{{"id", "paged-runtime-turn"}, {"items", nlohmann::json::array()}}})},
                                      {"nextCursor", nullptr}}),
                        "the retried history page decodes its typed result");
                std::optional<nlohmann::json> itemPage = bridge.receiveAppServer();
                expect(itemPage && itemPage->value("method", std::string{}) == "thread/items/list" &&
                           itemPage->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                           itemPage->at("params").value("turnId", std::string{}) == "paged-runtime-turn" &&
                           itemPage->at("params").value("limit", 0) == 80 &&
                           itemPage->at("params").value("sortDirection", std::string{}) == "desc",
                       "turn summaries schedule one bounded item page");
                if (itemPage)
                    expect(bridge.reply(*itemPage, {{"data", nlohmann::json::array()}, {"nextCursor", "older-items"}}),
                           "item pagination retains its continuation");
                itemPage = bridge.receiveAppServer();
                expect(itemPage && itemPage->value("method", std::string{}) == "thread/items/list" &&
                           itemPage->at("params").value("cursor", std::string{}) == "older-items",
                       "item pagination continues through the provider cursor");
                if (itemPage)
                    expect(bridge.reply(*itemPage, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                           "the final item page completes bounded hydration");
            }
            expect(!bridge.receiveAppServer(100ms), "history paging is never duplicated on the wire");

            NodeAction fork{thread, NodeActionKind::Fork};
            expect(sendAction(runtime.channels(), std::move(fork)), "fork enters the typed worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/fork" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                       request->at("params").value("excludeTurns", false),
                   "fork encodes one request addressed by the supplied NodeRef");
            if (request) {
                expect(operationTargets(runtime.graph(), request->at("id"), thread), "fork preserves its exact thread NodeRef");
                expect(bridge.replyError(*request, -32043, "focused fork rejection"), "fork decodes a typed provider error");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), request->at("id"));
                       }),
                       "fork error retires its correlated operation");
            }
            expect(!bridge.receiveAppServer(100ms), "fork is never dual-sent");
            NodeAction invalidFork{thread, NodeActionKind::Fork};
            invalidFork.payload.emplace("lastTurnId", Value("missing-boundary"));
            expect(sendAction(runtime.channels(), std::move(invalidFork)), "stale boundary reaches worker validation");
            expect(!bridge.receiveAppServer(100ms), "missing turn cannot silently fall back to a full-thread fork");

            const auto archivedIs = [&](bool expected) {
                std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                if (!read || read->find(thread->id()) != thread)
                    return false;
                const auto state = read->state(thread);
                const auto archived = state->fields.find("archived");
                return archived != state->fields.end() && archived->second.asBool() && *archived->second.asBool() == expected;
            };
            expect(bridge.appServerNotification("thread/archived", {{"threadId", "runtime-thread"}}) && waitUntil([&] {
                       return archivedIs(true);
                   }),
                   "unarchive coverage starts from authoritative archived state");
            NodeAction unarchive{thread, NodeActionKind::Unarchive};
            expect(sendAction(runtime.channels(), std::move(unarchive)), "unarchive enters the typed worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/unarchive" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread",
                   "unarchive encodes one request addressed by the supplied NodeRef");
            if (request) {
                expect(operationTargets(runtime.graph(), request->at("id"), thread), "unarchive preserves its exact thread NodeRef");
                expect(bridge.reply(*request, nlohmann::json::object()), "unarchive decodes its typed result");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), request->at("id"));
                       }),
                       "unarchive result retires its correlated operation");
            }
            expect(!bridge.receiveAppServer(100ms), "unarchive is never dual-sent");
            expect(bridge.appServerNotification("thread/unarchived", {{"threadId", "runtime-thread"}}) && waitUntil([&] {
                       return archivedIs(false);
                   }),
                   "authoritative unarchive restores the thread for prompt coverage");

            RuntimeAction create{RuntimeActionKind::CreateThread};
            create.correlation = "wire-create-correlation";
            create.promptText = "Create and send exactly once";
            create.attachments.push_back({"/tmp/wire-image.png", "wire-image.png", "image/png", std::nullopt});
            create.payload = {{"requestedName", Value("Unsupported ephemeral name")},
                              {"sectionId", Value("wire-section")},
                              {"threadStart",
                               Value(Value::Object{{"cwd", Value("/tmp/wire-create")},
                                                   {"projectId", Value("wire-project")},
                                                   {"baseInstructions", Value("Ephemeral base instructions")},
                                                   {"developerInstructions", Value("Ephemeral developer instructions")},
                                                   {"ephemeral", Value(true)}})},
                              {"turnStart", Value(Value::Object{{"approvalPolicy", Value("on-request")}})}};
            expect(sendAction(runtime.channels(), std::move(create)), "new-thread prompt enters the typed worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/start" &&
                       request->at("params").value("cwd", std::string{}) == "/tmp/wire-create" &&
                       request->at("params").value("baseInstructions", std::string{}) == "Ephemeral base instructions" &&
                       request->at("params").value("developerInstructions", std::string{}) ==
                           subscriptionFixtures().at("prefix").get<std::string>() + "Ephemeral developer instructions" &&
                       request->at("params").value("ephemeral", false) && request->at("params").value("projectId", "") == "wire-project" &&
                       !request->at("params").contains("historyMode"),
                   "Create Thread keeps ephemeral instructions and leaves app-server's "
                   "legacy history default authoritative");
            if (!request) {
                runtime.drainNotifications();
                return;
            }
            expect(
                bridge.reply(
                    *request,
                    {{"thread",
                      {{"id", "wire-created-thread"}, {"name", "Wire created"}, {"status", "idle"}, {"turns", nlohmann::json::array()}}}}),
                "thread/start decodes the canonical created thread");

            request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "thread/section/move" &&
                       request->at("params").value("sectionId", "") == "wire-section",
                   "new-thread section assignment follows successful creation");
            if (request)
                expect(bridge.replyError(*request, -32000, "section assignment failed"),
                       "section failure retains the created thread and does not resend the "
                       "first prompt");
            request = bridge.receiveAppServer();
            const nlohmann::json input = request && request->contains("params")
                                             ? request->at("params").value("input", nlohmann::json::array())
                                             : nlohmann::json::array();
            expect(request && request->value("method", std::string{}) == "turn/start" &&
                       request->at("params").value("threadId", std::string{}) == "wire-created-thread" &&
                       request->at("params").value("approvalPolicy", std::string{}) == "on-request" && input.size() == 2 &&
                       input.at(0).value("type", std::string{}) == "text" &&
                       input.at(0).value("text", std::string{}).find("Create and send exactly once") != std::string::npos &&
                       input.at(1).value("type", std::string{}) == "localImage" &&
                       input.at(1).value("path", std::string{}) == "/tmp/wire-image.png",
                   "the first ephemeral prompt skips metadata updates and moves text, "
                   "options, and attachment into one turn/start request");
            if (request) {
                expect(
                    bridge.reply(*request,
                                 {{"turn", {{"id", "wire-created-turn"}, {"status", "inProgress"}, {"items", nlohmann::json::array()}}}}),
                    "turn/start decodes its canonical turn result");
            }
            expect(!bridge.receiveAppServer(100ms), "the first new-thread prompt is never dual-sent");

            const NodeRef created = findNode(runtime.graph(), {NodeKind::Thread, "wire-created-thread"});
            const NodeRef active = findNode(runtime.graph(), scopedTurnNodeId("wire-created-thread", "wire-created-turn"));
            expect(created && active, "created-thread command results retain natural thread and turn nodes");
            if (created && active) {
                NodeAction steer{created, NodeActionKind::SubmitPrompt};
                steer.promptText = "Steer the exact active turn";
                steer.payload.emplace("model", "must-not-steer");
                steer.payload.emplace("summary", "must-not-steer");
                expect(sendAction(runtime.channels(), std::move(steer)), "active-turn steering enters the typed worker mailbox");
                request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "turn/steer" &&
                           request->at("params").value("threadId", std::string{}) == "wire-created-thread" &&
                           request->at("params").value("expectedTurnId", std::string{}) == "wire-created-turn" &&
                           !request->at("params").contains("model") && !request->at("params").contains("summary"),
                       "Submit while active encodes one turn/steer without start settings");
                if (request)
                    expect(bridge.reply(*request, {{"turnId", "wire-created-turn"}}), "turn/steer decodes its typed result");
                expect(!bridge.receiveAppServer(100ms), "steering is never dual-sent");
                NodeAction imageOnly{created, NodeActionKind::SubmitPrompt};
                imageOnly.attachments.push_back({"/tmp/pasted-image.png", "pasted-image.png", "image/png", std::nullopt});
                expect(sendAction(runtime.channels(), std::move(imageOnly)),
                       "image-only steering enters the existing worker admission path");
                request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "turn/steer" &&
                           request->at("params").at("input") ==
                               nlohmann::json::array({{{"type", "localImage"}, {"path", "/tmp/pasted-image.png"}}}),
                       "image-only input has a localImage and no fabricated empty text item");
                if (request)
                    expect(bridge.reply(*request, {{"turnId", "wire-created-turn"}}), "image-only steering decodes its typed result");
            }

            expect(bridge.appServerNotification(
                       "turn/completed",
                       {{"threadId", "wire-created-thread"},
                        {"turn", {{"id", "wire-created-turn"}, {"status", "completed"}, {"items", nlohmann::json::array()}}}}),
                   "created active turn receives its authoritative completion");
            replyAccountUsage(bridge);

            if (created) {
                NodeAction remove{created, NodeActionKind::Delete};
                expect(sendAction(runtime.channels(), std::move(remove)), "delete enters the typed worker mailbox");
                request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "thread/delete" &&
                           request->at("params").value("threadId", std::string{}) == "wire-created-thread",
                       "delete encodes one request addressed by the supplied NodeRef");
                if (request) {
                    expect(operationTargets(runtime.graph(), request->at("id"), created), "delete preserves its exact thread NodeRef");
                    expect(bridge.reply(*request, nlohmann::json::object()), "delete decodes its typed result");
                    expect(waitUntil([&] {
                               return operationRetired(runtime.graph(), request->at("id"));
                           }),
                           "delete result retires its correlated operation");
                }
                expect(!bridge.receiveAppServer(100ms), "delete is never dual-sent");
                expect(bridge.appServerNotification("thread/deleted", {{"threadId", "wire-created-thread"}}) && waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           return read && !read->find(created->id());
                       }),
                       "authoritative delete retires the exact created thread");
            }
            runtime.drainNotifications();
        }

        void itemHistoryHydrationHasAnExactConcurrencyCeiling(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "bounded item hydration has a stable thread target");
            if (!thread)
                return;
            {
                auto write = runtime.graph().write();
                write.setField(thread, "historyNextCursor", Value("bounded-items-page"));
                static_cast<void>(write.finish());
            }
            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::LoadHistory}),
                   "bounded item hydration enters the worker mailbox");
            const std::optional<nlohmann::json> turnPage = bridge.receiveAppServer();
            expect(turnPage && turnPage->value("method", std::string{}) == "thread/turns/list",
                   "bounded item hydration starts from one turn page");
            if (!turnPage)
                return;
            nlohmann::json turns = nlohmann::json::array();
            for (int index = 0; index < 10; ++index)
                turns.push_back({{"id", "bounded-turn-" + std::to_string(index)}, {"items", nlohmann::json::array()}});
            expect(bridge.reply(*turnPage, {{"data", std::move(turns)}, {"nextCursor", nullptr}}),
                   "ten turn summaries are delivered in one bounded page");

            std::vector<nlohmann::json> firstWave;
            for (int index = 0; index < 8; ++index) {
                const std::optional<nlohmann::json> request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "thread/items/list",
                       "the first item-hydration wave contains eight item pages");
                if (request)
                    firstWave.push_back(*request);
            }
            expect(firstWave.size() == 8, "the native item scheduler fills its exact eight-request ceiling");
            expect(!bridge.receiveAppServer(100ms), "a ninth item page waits while eight requests remain in flight");
            if (firstWave.size() != 8)
                return;

            expect(bridge.reply(firstWave[0], {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                   "one completed item page releases one scheduler slot");
            const std::optional<nlohmann::json> ninth = bridge.receiveAppServer();
            expect(ninth && ninth->value("method", std::string{}) == "thread/items/list",
                   "one completion admits exactly the ninth item page");
            expect(bridge.reply(firstWave[1], {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                   "a second completed item page releases the final queued turn");
            const std::optional<nlohmann::json> tenth = bridge.receiveAppServer();
            expect(tenth && tenth->value("method", std::string{}) == "thread/items/list",
                   "the second completion admits exactly the tenth item page");
            for (std::size_t index = 2; index < firstWave.size(); ++index)
                expect(bridge.reply(firstWave[index], {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                       "the remaining first-wave item page completes");
            if (ninth)
                expect(bridge.reply(*ninth, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}), "the ninth item page completes");
            if (tenth)
                expect(bridge.reply(*tenth, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}), "the tenth item page completes");
            expect(!bridge.receiveAppServer(100ms), "item hydration emits no extra pages after the ten turns complete");
            runtime.drainNotifications();
        }

        void conversationSnapshotsShareOneAdmissionAuthority(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "snapshot single-flight coverage has a stable thread target");
            if (!thread)
                return;

            {
                auto write = runtime.graph().write();
                write.setField(thread, "historyHasMore", Value(true));
                write.setField(thread, "historyNextCursor", Value("read-overlap-cursor"));
                static_cast<void>(write.finish());
            }

            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Reload}),
                   "reload enters the worker before competing Load More coverage");
            const std::optional<nlohmann::json> resumeRequest = bridge.receiveAppServer();
            expect(resumeRequest && resumeRequest->value("method", std::string{}) == "thread/resume" &&
                       resumeRequest->at("params").value("excludeTurns", false),
                   "reload owns one metadata-only resume before its history page");
            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::LoadHistory}),
                   "Load More reaches admission while reload resume is pending");
            expect(!bridge.receiveAppServer(100ms), "reload resume suppresses a competing history page");
            if (resumeRequest) {
                expect(bridge.reply(*resumeRequest, nlohmann::json::object()), "metadata-only reload resume completes");
                const std::optional<nlohmann::json> readRequest = bridge.receiveAppServer();
                expect(readRequest && readRequest->value("method", std::string{}) == "thread/turns/list" &&
                           readRequest->at("params").value("itemsView", std::string{}) == "summary",
                       "reload owns one bounded conversation snapshot");
                if (readRequest)
                    expect(bridge.reply(*readRequest, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                           "the sole reload page completes");
            }

            {
                auto write = runtime.graph().write();
                write.setField(thread, "historyHasMore", Value(true));
                write.setField(thread, "historyNextCursor", Value("page-overlap-cursor"));
                static_cast<void>(write.finish());
            }
            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::LoadHistory}),
                   "Load More enters the worker before competing reload coverage");
            const std::optional<nlohmann::json> pageRequest = bridge.receiveAppServer();
            expect(pageRequest && pageRequest->value("method", std::string{}) == "thread/turns/list",
                   "Load More owns one paginated conversation snapshot");
            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Reload}),
                   "reload reaches admission while thread/turns/list is pending");
            expect(!bridge.receiveAppServer(100ms), "thread/turns/list suppresses a competing reload snapshot");
            if (pageRequest)
                expect(bridge.reply(*pageRequest, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                       "the sole paginated snapshot completes");
            runtime.drainNotifications();
        }

        void firstNavigationDrainsTheExistingHistoryPager(UnixBridge& bridge, RunningRuntime& runtime) {
            NodeRef thread;
            {
                auto write = runtime.graph().write();
                NodeState state;
                state.fields = {{"historyHasMore", Value(true)}, {"historyNextCursor", Value("first-1")}};
                thread = write.upsert({NodeKind::Thread, "first-navigation"}, std::move(state));
                static_cast<void>(write.finish());
            }
            expect(sendAction(runtime.channels(),
                              NodeAction{thread, NodeActionKind::LoadHistory, {}, {}, {{"throughFirst", Value(true)}}, {}}),
                   "First enters the existing typed history action");
            for (int page = 1; page <= 3; ++page) {
                const auto request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == "thread/turns/list" &&
                           request->at("params").value("cursor", "") == "first-" + std::to_string(page) &&
                           request->at("params").value("sortDirection", "") == "desc",
                       "First sequentially follows authoritative cursors through the existing history pager");
                if (request) {
                    const nlohmann::json cursor = page == 3 ? nlohmann::json(nullptr) : nlohmann::json("first-" + std::to_string(page + 1));
                    expect(bridge.reply(*request, {{"data", nlohmann::json::array()}, {"nextCursor", cursor}}),
                           "First receives an earlier page");
                }
            }
            expect(!bridge.receiveAppServer(100ms), "First stops paging at the authoritative beginning");
            {
                auto write = runtime.graph().write();
                write.setField(thread, "historyNextCursor", Value("first-retry"));
                write.setField(thread, "historyHasMore", Value(true));
                static_cast<void>(write.finish());
            }
            expect(sendAction(runtime.channels(),
                              NodeAction{thread, NodeActionKind::LoadHistory, {}, {}, {{"throughFirst", Value(true)}}, {}}),
                   "First can request retained earlier history again");
            const auto failed = bridge.receiveAppServer();
            expect(failed.has_value(), "First failure coverage receives a request");
            if (failed) {
                expect(bridge.replyError(*failed, -32000, "First paging failed"), "First exposes history failure");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), failed->at("id"));
                       }),
                       "First failure retires its operation");
            }
            expect(!bridge.receiveAppServer(100ms), "First does not loop or automatically retry after failure");
            runtime.drainNotifications();
        }

        void initialDeveloperInstructions(UnixBridge& bridge, RunningRuntime& runtime) {
            const std::string body = "  Initial text\n";
            const std::string id = "initial-instruction-thread";
            RuntimeAction create{RuntimeActionKind::CreateThread};
            create.correlation = "initial-instructions";
            create.promptText = "First turn";
            create.payload = {{"threadStart", Value(Value::Object{{"cwd", Value("/tmp")}, {"developerInstructions", Value(body)}})},
                              {"turnStart", Value(Value::Object{})}};
            expect(sendAction(runtime.channels(), std::move(create)), "persistent creation admitted");
            const auto start = bridge.receiveAppServer();
            expect(start && start->value("method", "") == "thread/start" &&
                       start->at("params").at("developerInstructions") == subscriptionFixtures().at("prefix").get<std::string>() + body,
                   "the first prompt uses a complete developer message");
            if (start) {
                expect(bridge.reply(*start, {{"thread", {{"id", id}, {"status", "idle"}, {"turns", nlohmann::json::array()}}}}),
                       "persistent thread created");
            }

            const auto prompt = bridge.receiveAppServer();
            expect(prompt && prompt->value("method", "") == "turn/start", "no attachment write before the first turn");
            nlohmann::json turn{{"id", "first"}, {"status", "inProgress"}, {"items", nlohmann::json::array()}};
            if (prompt) {
                expect(bridge.reply(*prompt, {{"turn", turn}}), "first prompt accepted");
            }
            expect(!bridge.receiveAppServer(50ms), "turn acceptance alone does not materialize a rollout");
            turn["status"] = "completed";
            expect(bridge.appServerNotification("turn/completed", {{"threadId", id}, {"turn", turn}}), "first turn completed");
            const auto add = bridge.receiveAppServer();
            expect(add && add->value("method", "") == "thread/attachment/add" &&
                       add->at("params") == nlohmann::json{{"threadId", id},
                                                           {"attachmentType", "codexui.developerInstructions"},
                                                           {"identityKey", "1"},
                                                           {"payload", body}},
                   "first completed turn saves the raw body once");
            if (add) {
                expect(bridge.reply(*add, {{"attachment", add->at("params")}, {"outcome", "created"}}), "save acknowledged");
            }
            replyAccountUsage(bridge);
            expect(!bridge.receiveAppServer(50ms), "no second injection or history write");
            runtime.drainNotifications();
        }

        void instructionEdits(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto fixture = subscriptionFixtures();
            const std::string type = "codexui.developerInstructions";
            const std::string prefix = fixture.at("prefix");
            unsigned serial = 0;
            for (const auto& test : fixture.at("edits")) {
                const auto body = test.at("edit").get<std::string>();
                const auto failure = test.value("failure", "");
                const bool resume = test.value("resume", false);
                const std::string id = "instruction-" + std::to_string(++serial);
                auto write = runtime.graph().write();
                NodeState state;
                state.status = resume ? NodeStatus::NotLoaded : NodeStatus::Completed;
                state.fields = {{"path", Value("/saved/" + id)}, {"cwd", Value("/tmp")}, {"hydrationState", Value("ready")}};
                const auto thread = write.upsert({NodeKind::Thread, id}, std::move(state));
                static_cast<void>(write.finish());

                nlohmann::json data = {{{"attachmentType", type}, {"identityKey", "10"}, {"id", "active"}, {"payload", "old"}},
                                       {{"attachmentType", type}, {"identityKey", "9"}, {"id", "older"}, {"payload", "older"}}};
                const auto list = [&](std::string cursor) {
                    const auto request = bridge.receiveAppServer();
                    expect(request && request->value("method", "") == "thread/attachment/list" &&
                               request->at("params") == nlohmann::json{{"threadId", id}, {"limit", 100}},
                           "read the targeted history");
                    if (request) {
                        expect(bridge.reply(
                                   *request,
                                   {{"data", data}, {"nextCursor", cursor.empty() ? nlohmann::json(nullptr) : nlohmann::json(cursor)}}),
                               "history is delivered");
                    }
                };
                const auto idle = [&] {
                    auto read = runtime.graph().tryRead();

                    return read && !valueMember(*read->state(thread), "subscriptionPhase");
                };

                const auto apply = [&](const std::string& token, bool retry) {
                    NodeAction open{thread, NodeActionKind::ReadDeveloperInstructions};
                    open.correlation = token;
                    expect(sendAction(runtime.channels(), std::move(open)), "open editor");
                    list("");
                    expect(waitUntil([&] {
                               auto read = runtime.graph().tryRead();
                               const auto* history = read ? valueMember(*read->state(thread), "instructionHistory") : nullptr;

                               return history && history->asObject() &&
                                      exactStringFromValue(valueMember(*history->asObject(), "token")) == token &&
                                      exactStringFromValue(valueMember(*history->asObject(), retry ? "unsaved" : "text")) ==
                                          (retry ? body : "old");
                           }),
                           "editor receives latest numeric revision or the unsaved body");

                    NodeAction edit{thread, resume ? NodeActionKind::Resume : NodeActionKind::ChangeDeveloperInstructions};
                    edit.payload = {{"developerInstructions", Value(body)}, {"instructionRequest", Value(token)}};
                    expect(sendAction(runtime.channels(), std::move(edit)), "edit admitted");
                    if (resume) {
                        const auto request = bridge.receiveAppServer();
                        expect(request && request->value("method", "") == "thread/resume" &&
                                   request->at("params") == nlohmann::json{{"threadId", id}, {"excludeTurns", true}},
                               "resume has no developer overrides");
                        if (request) {
                            expect(bridge.reply(*request, {{"thread", {{"id", id}, {"status", {{"type", "idle"}}}}}}), "resume confirmed");
                        }
                    }

                    if (failure == "stale") {
                        data.front()["id"] = "newer";
                    } else if (failure == "active") {
                        expect(bridge.appServerNotification("thread/status/changed", {{"threadId", id}, {"status", {{"type", "active"}}}}),
                               "a turn starts while the revision is checked");
                    } else if (failure == "malformed") {
                        data.front()["identityKey"] = "01";
                    } else if (failure == "full") {
                        while (data.size() < 100) {
                            data.push_back({{"attachmentType", "unrelated"}});
                        }
                    }
                    list(failure == "page" ? "more" : "");
                };

                apply("open", false);
                if (body != "old" && (failure.empty() || failure == "save" || failure == "inject")) {
                    const auto request = bridge.receiveAppServer();
                    const nlohmann::json content{{"type", "input_text"}, {"text", prefix + body}};
                    const nlohmann::json message{{"type", "message"}, {"role", "developer"}, {"content", {content}}};
                    expect(request && request->value("method", "") == "thread/inject_items" &&
                               request->at("params") == nlohmann::json{{"threadId", id}, {"items", {message}}},
                           "one complete developer message");
                    if (request && failure == "inject") {
                        expect(bridge.replyError(*request, -32000, "injection rejected"), "injection error delivered");
                    } else if (request) {
                        expect(bridge.reply(*request, nlohmann::json::object()), "injection confirmed");
                        if (failure == "save") {
                            const auto add = bridge.receiveAppServer();
                            expect(add && add->value("method", "") == "thread/attachment/add" &&
                                       bridge.replyError(*add, -32000, "save rejected"),
                                   "save error delivered");
                            expect(waitUntil(idle), "failed save retires");
                            apply("retry", true);
                        }
                        const auto add = bridge.receiveAppServer();
                        const nlohmann::json params{{"threadId", id}, {"attachmentType", type}, {"identityKey", "11"}, {"payload", body}};
                        expect(add && add->value("method", "") == "thread/attachment/add" && add->at("params") == params,
                               "only the raw text is persisted at a fresh identity");
                        if (add) {
                            expect(bridge.reply(*add, {{"attachment", params}, {"outcome", "created"}}), "save confirmed");
                        }
                    }
                }
                expect(waitUntil(idle) && !bridge.receiveAppServer(50ms), "no duplicate edit, unsubscribe or unintended save");
                runtime.drainNotifications();
            }
        }

        void explicitSubscriptionsPreserveHistory(UnixBridge& bridge, RunningRuntime& runtime) {
            auto fixtures = subscriptionFixtures();
            fixtures.at("cases").push_back({{"name", "unloaded status after acknowledgement"},
                                            {"status", "unsubscribed"},
                                            {"unloadViaStatus", true},
                                            {"options", nlohmann::json::object()}});
            unsigned serial = 0;
            for (const auto& scenario : fixtures.at("cases")) {
                const std::string id = "subscription-fixture-" + std::to_string(++serial);
                NodeRef thread;
                NodeRef turn;
                {
                    auto write = runtime.graph().write();
                    NodeState state;
                    state.status = NodeStatus::Completed;
                    state.fields = {{"path", Value("/saved/" + id)}, {"cwd", Value("/tmp")}, {"hydrationState", Value("ready")}};
                    thread = write.upsert({NodeKind::Thread, id}, std::move(state));
                    turn = write.upsert(scopedTurnNodeId(id, "retained"));
                    write.setParent(thread, turn);
                    static_cast<void>(write.finish());
                }
                const auto phase = [&] {
                    auto read = runtime.graph().tryRead();
                    return read ? exactStringFromValue(valueMember(*read->state(thread), "subscriptionPhase")) : std::string("busy");
                };
                expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Unsubscribe}),
                       "plain unsubscribe enters the worker");
                const auto metadata = bridge.receiveAppServer();
                expect(metadata && metadata->value("method", "") == "fs/getMetadata" &&
                           metadata->at("params").value("path", "") == "/saved/" + id,
                       "saved rollout is checked through the server before unsubscribing");
                const bool materialized = scenario.value("failure", "") != "persistence";
                if (metadata) {
                    expect(bridge.reply(*metadata, {{"isFile", materialized}}), "server confirms whether the rollout is materialized");
                }
                const auto unsubscribe = bridge.receiveAppServer(materialized ? 5s : 100ms);
                expect(!materialized || (unsubscribe && unsubscribe->value("method", "") == "thread/unsubscribe" &&
                                         unsubscribe->at("params").value("threadId", "") == id),
                       "plain unsubscribe targets the captured thread");
                if (scenario.value("closeBeforeAck", false)) {
                    expect(bridge.appServerNotification("thread/closed", {{"threadId", id}}), "closure can precede acknowledgement");
                }
                if (scenario.value("duplicateBeforeAck", false)) {
                    expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Unsubscribe}),
                           "duplicate unsubscribe before acknowledgement");
                    expect(waitUntil([&] {
                               auto read = runtime.graph().tryRead();
                               return read && !valueMember(*read->state(thread), "resumeOptions");
                           }),
                           "plain unsubscribe has no pending resume");
                }
                if (unsubscribe) {
                    if (scenario.value("failure", "") == "unsubscribe") {
                        expect(bridge.replyError(*unsubscribe, -32000, "unsubscribe rejected"), "unsubscribe failure is delivered");
                    } else {
                        expect(bridge.reply(*unsubscribe, {{"status", scenario.at("status")}}), "unsubscribe acknowledgement is delivered");
                    }
                }
                if (scenario.value("duplicateAfterAck", false)) {
                    expect(waitUntil([&] {
                               return phase() == "paused";
                           }),
                           "unsubscribe acknowledgement keeps the thread paused");
                    expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Unsubscribe}),
                           "duplicate unsubscribe after acknowledgement");
                }
                if (materialized && !scenario.value("closeBeforeAck", false) && scenario.value("status", "") != "notLoaded" &&
                    scenario.value("failure", "") != "unsubscribe") {
                    expect(!bridge.receiveAppServer(40ms), "acknowledgement alone cannot resume the thread");
                    if (scenario.value("unloadViaStatus", false)) {
                        expect(bridge.appServerNotification("thread/status/changed",
                                                            {{"threadId", id}, {"status", {{"type", "notLoaded"}}}}),
                               "status notification confirms unloading without thread/closed");
                    } else {
                        expect(bridge.appServerNotification("thread/closed", {{"threadId", id}}), "server confirms actual unloading");
                    }
                }
                const bool shouldResume = materialized && !scenario.value("duplicateBeforeAck", false) &&
                                          !scenario.value("duplicateAfterAck", false) && scenario.value("failure", "") != "unsubscribe";
                if (shouldResume) {
                    expect(waitUntil([&] {
                               auto read = runtime.graph().tryRead();

                               return read && read->state(thread)->status == NodeStatus::NotLoaded;
                           }),
                           "app-server confirms the thread is unloaded");
                    expect(!bridge.receiveAppServer(40ms), "closure alone never resumes the thread");
                    NodeAction action{thread, NodeActionKind::Resume};
                    action.payload = objectFromJson(scenario.at("options"));
                    expect(sendAction(runtime.channels(), std::move(action)), "explicit resume admitted");
                    const auto resume = bridge.receiveAppServer();
                    auto parameters = scenario.at("options");
                    parameters["threadId"] = id;
                    parameters["excludeTurns"] = true;
                    if (!resume || resume->value("method", "") != "thread/resume" || resume->at("params") != parameters) {
                        std::cerr << "Subscription scenario " << scenario.at("name") << ": received "
                                  << (resume ? resume->dump() : "no request") << '\n';
                    }
                    expect(resume && resume->value("method", "") == "thread/resume" && resume->at("params") == parameters,
                           "resume preserves exact authored replacements and omits unrelated settings");
                    if (resume) {
                        if (scenario.value("unloadViaStatus", false)) {
                            expect(bridge.appServerNotification("thread/status/changed",
                                                                {{"threadId", id}, {"status", {{"type", "notLoaded"}}}}),
                                   "duplicate unloaded status reaches a pending resume");
                            expect(!bridge.receiveAppServer(40ms), "duplicate unloaded status does not send another resume");
                        }
                        if (scenario.value("failure", "") == "resume") {
                            expect(bridge.replyError(*resume, -32000, "resume rejected"), "resume failure is delivered");
                        } else {
                            expect(bridge.reply(*resume, {{"thread", {{"id", id}, {"status", {{"type", "idle"}}}}}}),
                                   "resume confirms loaded metadata");
                        }
                    }
                    expect(waitUntil([&] {
                               return phase() == (scenario.value("failure", "") == "resume" ? "paused" : "");
                           }),
                           "resume retires its pending phase without inventing success on failure");
                } else {
                    expect(!bridge.receiveAppServer(40ms), "plain or failed unsubscribe never sends resume");
                }
                expect(materialized || !unsubscribe, "unmaterialized threads remain subscribed and loaded");
                {
                    auto read = runtime.graph().tryRead();
                    expect(read && read->find(thread->id()) == thread && read->parent(turn) == thread,
                           "unsubscribe and closure preserve thread identity and existing history");
                }
                runtime.drainNotifications();
            }
        }

        void staleHistoryFailureIsSemanticallyInert(UnixBridge& bridge, RunningRuntime& runtime) {
            constexpr std::string_view ThreadId = "stale-history-thread";
            constexpr std::string_view ErrorText = "late history failure must remain invisible";
            NodeRef thread;
            {
                auto write = runtime.graph().write();
                NodeState state;
                state.fields = {{"historyHasMore", Value(true)}, {"historyNextCursor", Value("stale-cursor")}};
                thread = write.upsert({NodeKind::Thread, std::string(ThreadId)}, std::move(state));
                static_cast<void>(write.finish());
            }
            static_cast<void>(runtime.takeProtocolDiagnostics());

            NodeAction action{thread, NodeActionKind::LoadHistory};
            expect(sendAction(runtime.channels(), std::move(action)), "stale-history coverage admits one exact action");
            const std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/turns/list" &&
                       operationTargets(runtime.graph(), request->at("id"), thread),
                   "stale-history coverage observes the target-owned Operation");
            if (!request)
                return;

            {
                auto write = runtime.graph().write();
                write.remove(thread);
                static_cast<void>(write.finish());
            }
            expect(operationRetired(runtime.graph(), request->at("id")), "removing the history target cascades its pending Operation");
            static_cast<void>(runtime.takeProtocolDiagnostics());
            expect(bridge.replyError(*request, -32055, std::string(ErrorText)),
                   "the retired history request receives its late provider failure");
            expect(bridge.appServerNotification("thread/started",
                                                {{"thread", {{"id", "stale-history-barrier"}, {"name", "Stale history barrier"}}}}) &&
                       waitUntil([&] {
                           return static_cast<bool>(findNode(runtime.graph(), {NodeKind::Thread, "stale-history-barrier"}));
                       }),
                   "a later wire frame proves the late callback has settled");

            const std::vector<ProtocolDiagnostic> effects = runtime.takeProtocolDiagnostics();
            expect(std::ranges::any_of(effects,
                                       [](const ProtocolDiagnostic& effect) {
                                           return diagnosticField(effect, "direction") == "client error" &&
                                                  diagnosticField(effect, "subject") == "thread/turns/list";
                                       }),
                   "the late history failure remains visible to protocol diagnostics");
            const NodeRef notice = findNode(runtime.graph(), {NodeKind::Notice, "local-worker-notice"});
            const std::optional<NodeGraph::ReadAccess> noticeRead = runtime.graph().tryRead();
            const Value* noticeMessage = notice && noticeRead ? valueMember(*noticeRead->state(notice), "message") : nullptr;
            expect(!noticeMessage || !noticeMessage->asString() || noticeMessage->asString()->find(ErrorText) == std::string::npos,
                   "a stale history failure cannot become authoritative visible notice "
                   "state");
            expect(!findNode(runtime.graph(), {NodeKind::Thread, std::string(ThreadId)}),
                   "the stale history result cannot recreate its retired thread");
        }

        void forksPersistSourceMembership(UnixBridge& bridge, RunningRuntime& runtime) {
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/fork-membership.json");
            const auto fixtures = nlohmann::json::parse(input);
            const auto section = [](const std::string& id) {
                return id.empty() ? nlohmann::json(nullptr) : nlohmann::json{{"id", id}, {"name", id}};
            };
            for (const auto& fixture : fixtures) {
                const std::string name = fixture.at("name");
                const std::string sourceId = "membership-source-" + name;
                const std::string forkId = "membership-fork-" + name;
                const std::string projectId = fixture.at("projectId"), sectionId = fixture.at("sectionId");
                const std::string originalProject = fixture.at("forkProjectId"), originalSection = fixture.at("forkSectionId");
                const std::string rejected = fixture.value("reject", "");
                const nlohmann::json source{{"id", sourceId},
                                            {"name", "Find Slides"},
                                            {"cwd", "/source-workspace"},
                                            {"projectId", projectId},
                                            {"section", section(sectionId)},
                                            {"status", "idle"},
                                            {"forkedFromId", nullptr},
                                            {"parentThreadId", nullptr},
                                            {"turns",
                                             nlohmann::json::array({{{"id", "first"}, {"status", "completed"}},
                                                                    {{"id", "middle"}, {"status", "completed"}},
                                                                    {{"id", "last"}, {"status", "completed"}}})}};
                expect(bridge.appServerNotification("thread/started", {{"thread", source}}), name + ": source metadata delivered");
                const auto sourceNode = findNode(runtime.graph(), {NodeKind::Thread, sourceId});
                expect(static_cast<bool>(sourceNode), name + ": source exists");
                NodeAction action{sourceNode, NodeActionKind::Fork};
                if (fixture.contains("lastTurnId")) {
                    action.payload.emplace("lastTurnId", Value(fixture.at("lastTurnId").get<std::string>()));
                }
                const bool ephemeral = fixture.value("ephemeral", false);
                if (!ephemeral) {
                    action.payload.emplace("requestedName", Value("Find Slides (fork 1)"));
                }
                if (fixture.at("options").get<bool>()) {
                    action.payload.emplace("cwd", Value("/fork-workspace"));
                    action.payload.emplace("baseInstructions", Value("Fork base"));
                    action.payload.emplace("developerInstructions", Value("Fork developer"));
                    action.payload.emplace("ephemeral", Value(ephemeral));
                }
                expect(sendAction(runtime.channels(), std::move(action)), name + ": fork admitted");
                const auto request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == "thread/fork", name + ": one fork request");
                if (request) {
                    expect(request->at("params").value("lastTurnId", "") == fixture.value("lastTurnId", ""),
                           name + ": fork retains the selected inclusive boundary");
                    expect(static_cast<bool>(findNode(runtime.graph(), scopedTurnNodeId(sourceId, "last"))),
                           name + ": source retains later history");
                    expect(request->at("params").value("cwd", "") == (fixture.at("options").get<bool>() ? "/fork-workspace" : ""),
                           name + ": workspace option is independent of grouping");
                    if (fixture.value("moveSource", false)) {
                        auto moved = source;
                        moved["projectId"] = "moved-project";
                        moved["section"] = section("moved-section");
                        expect(bridge.appServerNotification("thread/started", {{"thread", moved}}), name + ": source moved in flight");
                    }
                    nlohmann::json forked{{"id", forkId},
                                          {"name", "Provider title"},
                                          {"cwd", "/fork-workspace"},
                                          {"projectId", originalProject},
                                          {"section", section(originalSection)},
                                          {"forkedFromId", sourceId},
                                          {"parentThreadId", nullptr},
                                          {"status", "idle"},
                                          {"turns", nlohmann::json::array()}};
                    expect(bridge.reply(*request, {{"thread", forked}}), name + ": fork result delivered");
                    std::vector<nlohmann::json> assignments;
                    std::unordered_map<std::string, int> methods;
                    std::optional<nlohmann::json> history;
                    const bool overrideInstructions = fixture.at("options").get<bool>() && !ephemeral;
                    const int expectedCount =
                        1 + (overrideInstructions ? 3 : 0) + !ephemeral + (projectId != originalProject) + (sectionId != originalSection);
                    for (int index = 0; index < expectedCount; ++index) {
                        const auto pending = bridge.receiveAppServer();
                        expect(static_cast<bool>(pending), name + ": completion request delivered");
                        if (pending) {
                            const auto method = pending->value("method", "");
                            ++methods[method];
                            expect(pending->at("params").value("threadId", "") == forkId, name + ": completion targets the fork");
                            if (method == "thread/metadata/update" || method == "thread/section/move") {
                                assignments.push_back(*pending);
                            } else if (method == "thread/attachment/list") {
                                expect(bridge.reply(*pending, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                                       "fork history delivered");
                            } else if (method == "thread/inject_items") {
                                expect(bridge.reply(*pending, nlohmann::json::object()), "fork override acknowledged");
                            } else if (method == "thread/attachment/add") {
                                expect(pending->at("params").at("payload") == "Fork developer", "fork retains exact override");
                                expect(bridge.reply(*pending, {{"attachment", pending->at("params")}}), "fork revision saved");
                            } else if (method == "thread/turns/list") {
                                history = *pending;
                            } else {
                                expect(method == "thread/name/set", name + ": no unexpected completion operation");
                                expect(bridge.reply(*pending, nlohmann::json::object()), name + ": rename acknowledged");
                            }
                        }
                    }
                    expect(methods["thread/metadata/update"] == (projectId != originalProject),
                           name + ": project assignment only on mismatch");
                    expect(methods["thread/section/move"] == (sectionId != originalSection),
                           name + ": section assignment only on mismatch");
                    expect(methods["thread/inject_items"] == overrideInstructions &&
                               methods["thread/attachment/add"] == overrideInstructions,
                           name + ": only explicit persistent overrides update fork history");
                    expect(methods["thread/name/set"] == !ephemeral, name + ": ephemeral fork avoids rename");
                    const auto forkNode = findNode(runtime.graph(), {NodeKind::Thread, forkId});
                    ui::NodeGraphUiAdapter adapter(runtime.graph());
                    std::optional<ui::ThreadListRow> before;
                    static_cast<void>(waitUntil([&] {
                        before = adapter.threadRow(forkNode);
                        return before.has_value();
                    }));
                    expect(before && before->projectId == originalProject && before->sectionId == originalSection,
                           name + ": unacknowledged membership is not projected optimistically");
                    NodeAction prompt{forkNode, NodeActionKind::SubmitPrompt};
                    prompt.promptText = "Answer while assignments and history are pending";
                    expect(sendAction(runtime.channels(), std::move(prompt)), name + ": first prompt admitted");
                    const auto turn = bridge.receiveAppServer();
                    expect(turn && turn->value("method", "") == "turn/start",
                           name + ": first prompt is independent of membership and history");
                    if (turn) {
                        expect(bridge.reply(
                                   *turn,
                                   {{"turn", {{"id", "membership-turn"}, {"status", "completed"}, {"items", nlohmann::json::array()}}}}),
                               name + ": prompt acknowledged");
                    }
                    if (fixture.value("reverse", false)) {
                        std::ranges::reverse(assignments);
                    }
                    for (const auto& assignment : assignments) {
                        const bool project = assignment.at("method") == "thread/metadata/update";
                        const std::string kind = project ? "project" : "section";
                        expect(assignment.at("params").at(project ? "projectId" : "sectionId") == (project ? nlohmann::json(projectId)
                                                                                                   : sectionId.empty()
                                                                                                       ? nlohmann::json(nullptr)
                                                                                                       : nlohmann::json(sectionId)),
                               name + ": assignment retains source membership at submission");
                        if (rejected == kind) {
                            expect(bridge.replyError(assignment, -32000, "fixture " + kind + " assignment failed"),
                                   name + ": assignment rejected");
                        } else if (project) {
                            forked["projectId"] = projectId;
                            // A project result can contain section metadata captured before its concurrent move.
                            auto projectResult = forked;
                            projectResult["section"] = section(originalSection);
                            expect(bridge.reply(assignment, {{"thread", projectResult}}), name + ": project acknowledged");
                        } else {
                            forked["section"] = section(sectionId);
                            expect(bridge.reply(assignment, nlohmann::json::object()), name + ": empty section acknowledgement accepted");
                        }
                    }
                    if (history) {
                        expect(bridge.reply(*history, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                               name + ": history completes independently");
                    }
                    expect(waitUntil([&] {
                               const auto row = adapter.threadRow(forkNode);
                               return row && row->projectId == (rejected == "project" ? originalProject : projectId) &&
                                      row->sectionId == (rejected == "section" ? originalSection : sectionId);
                           }),
                           name + ": authoritative projection reflects acknowledged memberships only");
                    if (!rejected.empty()) {
                        expect(waitUntil([&] {
                                   auto read = runtime.graph().tryRead();
                                   const auto notice = read ? read->find({NodeKind::Notice, "local-worker-notice"}) : NodeRef{};
                                   return notice && exactStringFromValue(valueMember(*read->state(notice), "message")) ==
                                                        "fixture " + rejected + " assignment failed";
                               }),
                               name + ": assignment failure remains visible");
                    }
                    if (rejected.empty() && !fixture.value("moveSource", false)) {
                        expect(waitUntil([&] {
                                   const auto snapshot = adapter.threads(forkNode);
                                   bool nested = false;
                                   const auto inspect = [&](const auto& self, const auto& rows) -> void {
                                       for (const auto& row : rows) {
                                           if (row.id == sourceId) {
                                               nested = std::ranges::any_of(row.children, [&](const auto& child) {
                                                   return child.id == forkId;
                                               });
                                           }
                                           self(self, row.children);
                                       }
                                   };
                                   if (snapshot) {
                                       inspect(inspect, snapshot->roots);
                                   }
                                   return nested;
                               }),
                               name + ": fork is nested beneath its source in the project tree");
                    }
                    expect(!bridge.receiveAppServer(80ms), name + ": no duplicate request or automatic mutation retry");
                }
                runtime.drainNotifications();
            }
        }

        void creationAssignsOnlyTheReturnedGroup(UnixBridge& bridge, RunningRuntime& runtime) {
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/context-menu-creation.json");
            const auto fixtures = nlohmann::json::parse(input);
            for (const auto& fixture : fixtures) {
                const std::string kind = fixture.at("kind"), failure = fixture.at("failure");
                const bool project = kind == "project";
                const std::string sourceId = "creation-source-" + kind + "-" + failure;
                const nlohmann::json source{{"id", sourceId},
                                            {"name", "Original"},
                                            {"status", "idle"},
                                            {"projectId", "old-project"},
                                            {"section", {{"id", "old-section"}, {"name", "Old"}}}};
                expect(bridge.appServerNotification("thread/started", {{"thread", source}}), "creation source delivered");
                const auto target = findNode(runtime.graph(), {NodeKind::Thread, sourceId});
                expect(bool(target), "creation source is authoritative");
                RuntimeAction action{project ? RuntimeActionKind::CreateProject : RuntimeActionKind::CreateSection};
                action.payload = {{"name", Value("Chosen name")}, {"threadId", Value(sourceId)}};
                if (project) {
                    action.payload.emplace("idempotencyKey", Value("identity-" + sourceId));
                    action.payload.emplace("roots", Value(Value::Array{}));
                }
                expect(sendAction(runtime.channels(), std::move(action)), "create-and-assign enters the existing runtime path");
                const auto request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == (project ? "project/create" : "threadSection/create"),
                       "one group creation is sent");
                if (request) {
                    expect(!request->at("params").contains("threadId"), "assignment context is not sent in the creation request");
                    if (failure == "create") {
                        expect(bridge.replyError(*request, -32000, "creation denied"), "creation failure delivered");
                    } else {
                        if (failure == "retired-target") {
                            expect(bridge.appServerNotification("thread/deleted", {{"threadId", sourceId}}), "target retirement delivered");
                            expect(waitUntil([&] {
                                       return !findNode(runtime.graph(), {NodeKind::Thread, sourceId});
                                   }),
                                   "target retires before creation completes");
                        }
                        const nlohmann::json group{{"id", "returned-" + sourceId}, {"name", "Chosen name"}};
                        expect(bridge.reply(*request, {{kind, group}}), "creation returns an authoritative group ID");
                    }
                    int assignments = 0;
                    bool receiving = true;
                    for (int count = 0; receiving && count < 12; ++count) {
                        const auto pending = bridge.receiveAppServer(100ms);
                        receiving = bool(pending);
                        if (pending) {
                            const auto method = pending->value("method", "");
                            if (method == "thread/metadata/update" || method == "thread/section/move") {
                                ++assignments;
                                expect(pending->at("params") ==
                                           nlohmann::json{{"threadId", sourceId}, {kind + "Id", "returned-" + sourceId}},
                                       "assignment uses the returned ID and original context thread");
                                if (failure == "assign") {
                                    expect(bridge.replyError(*pending, -32000, "assignment denied"), "assignment failure delivered");
                                } else {
                                    auto assigned = source;
                                    if (project) {
                                        assigned["projectId"] = "returned-" + sourceId;
                                    }
                                    expect(bridge.reply(
                                               *pending,
                                               project ? nlohmann::json{{"thread", assigned}}
                                                       : nlohmann::json{{"threadId", sourceId}, {"sectionId", "returned-" + sourceId}}),
                                           "assignment acknowledged");
                                }
                            } else {
                                expect(method == "thread/list" || method == "project/list" || method == "threadSection/list",
                                       "only existing browser queries are refreshed");
                                expect(bridge.reply(*pending, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                                       "query refresh acknowledged");
                            }
                        }
                    }
                    expect(assignments == (failure == "create" || failure == "retired-target" ? 0 : 1),
                           "creation and target failures cannot dispatch assignments or retries");
                    if (!failure.empty()) {
                        expect(waitUntil([&] {
                                   auto read = runtime.graph().tryRead();
                                   const auto notice = read ? read->find({NodeKind::Notice, "local-worker-notice"}) : NodeRef{};
                                   const auto message =
                                       notice ? exactStringFromValue(valueMember(*read->state(notice), "message")) : std::string{};
                                   return message.find(failure == "retired-target" ? "Group created, but assignment could not be sent"
                                                       : failure == "create"       ? "creation denied"
                                                                                   : "assignment denied") != std::string::npos;
                               }),
                               "creation and assignment failures are reported accurately");
                    }
                    if (failure != "retired-target") {
                        ui::NodeGraphUiAdapter adapter(runtime.graph());
                        expect(waitUntil([&] {
                                   const auto row = adapter.threadRow(target);
                                   return row && (project ? row->projectId : row->sectionId) ==
                                                     (failure.empty() ? "returned-" + sourceId : "old-" + kind);
                               }),
                               "confirmed membership changes only after successful assignment");
                    }
                }
                runtime.drainNotifications();
            }
        }

        void firstPromptAfterForkStartsANewTurn(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef source = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(source), "successful fork coverage has a stable source thread");
            if (!source)
                return;

            NodeAction fork{source, NodeActionKind::Fork};
            fork.payload = {{"requestedName", Value("Runtime thread (fork 1)")},
                            {"cwd", Value("/fork-workspace")},
                            {"baseInstructions", Value("Fork base")},
                            {"developerInstructions", Value("Fork developer")},
                            {"ephemeral", Value(true)}};
            expect(sendAction(runtime.channels(), std::move(fork)), "successful fork enters the typed worker mailbox");
            std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/fork" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                       request->at("params").value("cwd", std::string{}) == "/fork-workspace" &&
                       request->at("params").value("baseInstructions", std::string{}) == "Fork base" &&
                       request->at("params").value("developerInstructions", std::string{}) ==
                           subscriptionFixtures().at("prefix").get<std::string>() + "Fork developer" &&
                       request->at("params").value("ephemeral", false) && request->at("params").value("excludeTurns", false) &&
                       !request->at("params").contains("requestedName") && !request->at("params").contains("name"),
                   "successful fork sends adjustable options but keeps its chosen name "
                   "out of thread/fork");
            if (!request)
                return;
            const nlohmann::json forkedThread{{"id", "runtime-fork"},
                                              {"name", "Runtime fork"},
                                              {"forkedFromId", "runtime-thread"},
                                              {"status", "idle"},
                                              {"createdAt", 3},
                                              {"updatedAt", 4},
                                              {"recencyAt", 4},
                                              {"turns", nlohmann::json::array()}};
            expect(bridge.reply(*request, {{"thread", forkedThread}}), "successful fork result is delivered");

            NodeRef forked;
            expect(waitUntil([&] {
                       forked = findNode(runtime.graph(), {NodeKind::Thread, "runtime-fork"});
                       if (!forked)
                           return false;
                       auto read = runtime.graph().tryRead();
                       if (!read)
                           return false;
                       const auto state = read->state(forked);
                       const auto overlay = state->fields.find("localNameOverlay");
                       return overlay != state->fields.end() && overlay->second.asString() &&
                              *overlay->second.asString() == "Runtime thread (fork 1)";
                   }),
                   "successful fork immediately applies its chosen local name");
            expect(static_cast<bool>(forked), "successful fork retains its authoritative thread node");
            if (!forked)
                return;
            const std::optional<nlohmann::json> historyPage = bridge.receiveAppServer();
            expect(historyPage && historyPage->value("method", std::string{}) == "thread/turns/list" &&
                       historyPage->at("params").value("threadId", std::string{}) == "runtime-fork" &&
                       historyPage->at("params").value("itemsView", std::string{}) == "summary",
                   "metadata-only fork hydrates copied history through bounded pages");
            NodeAction prompt{forked, NodeActionKind::SubmitPrompt};
            prompt.promptText = "Answer after a successful fork";
            expect(sendAction(runtime.channels(), std::move(prompt)), "the first fork prompt enters the typed worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "turn/start" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-fork",
                   "the first fork prompt starts immediately without a redundant read or "
                   "resume");
            if (!request)
                return;
            expect(bridge.reply(*request,
                                {{"turn", {{"id", "runtime-fork-turn"}, {"status", "inProgress"}, {"items", nlohmann::json::array()}}}}),
                   "the first fork prompt acknowledgement is delivered");
            if (historyPage)
                expect(bridge.reply(*historyPage, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                       "fork history can complete after its first prompt starts");
            expect(bridge.appServerNotification(
                       "turn/completed",
                       {{"threadId", "runtime-fork"},
                        {"turn", {{"id", "runtime-fork-turn"}, {"status", "completed"}, {"items", nlohmann::json::array()}}}}),
                   "the fork turn reaches an authoritative terminal state");
            replyAccountUsage(bridge);
            runtime.drainNotifications();
        }

        void ordinaryThreadPromptStillStartsAndCompletes(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "ordinary prompt coverage has a stable thread");
            if (!thread)
                return;

            {
                auto write = runtime.graph().write();
                write.setStatus(thread, NodeStatus::Completed);
                write.setField(thread, "status", Value("notLoaded"));
                write.setField(thread, "hydrationState", Value("ready"));
                static_cast<void>(write.finish());
            }
            NodeAction prompt{thread, NodeActionKind::SubmitPrompt};
            prompt.promptText = "Answer an ordinary thread prompt";
            expect(sendAction(runtime.channels(), std::move(prompt)), "an ordinary prompt enters the typed worker mailbox");
            std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "turn/start" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread",
                   "typed completed state overrides conflicting raw notLoaded text");
            if (!request)
                return;
            expect(
                bridge.reply(*request,
                             {{"turn", {{"id", "ordinary-runtime-turn"}, {"status", "inProgress"}, {"items", nlohmann::json::array()}}}}),
                "the ordinary prompt acknowledgement is delivered");
            expect(bridge.appServerNotification(
                       "turn/completed",
                       {{"threadId", "runtime-thread"},
                        {"turn", {{"id", "ordinary-runtime-turn"}, {"status", "completed"}, {"items", nlohmann::json::array()}}}}),
                   "the ordinary prompt reaches an authoritative terminal state");
            replyAccountUsage(bridge);
            runtime.drainNotifications();

            const auto activeTurnCleared = [&] {
                const std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                return read && read->related(thread, RelationKind::ActiveTurn).empty();
            };
            expect(waitUntil(activeTurnCleared), "the ordinary prompt releases its active-turn relation");

            {
                auto write = runtime.graph().write();
                write.setStatus(thread, NodeStatus::NotLoaded);
                write.setField(thread, "status", Value("completed"));
                write.setField(thread, "hydrationState", Value("ready"));
                static_cast<void>(write.finish());
            }
            NodeAction resumedPrompt{thread, NodeActionKind::SubmitPrompt};
            resumedPrompt.promptText = "Resume from typed thread state";
            expect(sendAction(runtime.channels(), std::move(resumedPrompt)), "a typed not-loaded prompt enters the worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/resume" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                       request->at("params").value("excludeTurns", false),
                   "typed not-loaded state overrides conflicting raw completed text");
            if (request)
                expect(bridge.reply(*request, nlohmann::json::object()), "the typed-state resume acknowledgement is delivered");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "turn/start" &&
                       request->at("params").value("threadId", std::string{}) == "runtime-thread",
                   "the resumed prompt continues through one turn/start");
            if (request)
                expect(bridge.reply(
                           *request,
                           {{"turn", {{"id", "resumed-runtime-turn"}, {"status", "inProgress"}, {"items", nlohmann::json::array()}}}}),
                       "the resumed prompt acknowledgement is delivered");
            expect(bridge.appServerNotification(
                       "turn/completed",
                       {{"threadId", "runtime-thread"},
                        {"turn", {{"id", "resumed-runtime-turn"}, {"status", "completed"}, {"items", nlohmann::json::array()}}}}),
                   "the resumed prompt reaches an authoritative terminal state");
            replyAccountUsage(bridge);
            runtime.drainNotifications();
            expect(waitUntil(activeTurnCleared), "the resumed prompt releases its active-turn relation");
            {
                auto write = runtime.graph().write();
                write.setStatus(thread, NodeStatus::Completed);
                write.setField(thread, "status", Value("idle"));
                static_cast<void>(write.finish());
            }
        }

        void runtimeRefreshActionsHaveExactRequestCardinality(UnixBridge& bridge, RunningRuntime& runtime) {
            RuntimeAction refresh{RuntimeActionKind::RefreshThreads};
            refresh.payload = {{"limit", Value(std::uint64_t{17})}};
            expect(sendAction(runtime.channels(), std::move(refresh)), "thread refresh enters the worker mailbox");
            std::optional<nlohmann::json> request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/list" && request->at("params").value("limit", 0) == 100 &&
                       request->at("params").value("sortKey", std::string{}) == "recency_at" &&
                       request->at("params").value("sortDirection", std::string{}) == "desc" &&
                       request->at("params").value("useStateDbOnly", false) && !request->at("params").contains("cursor"),
                   "thread refresh emits the fast DB-only Recent first page");
            if (request)
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({listedThread()})}, {"nextCursor", "discarded-fast-cursor"}}),
                       "fast thread refresh page is delivered immediately");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/list" && request->at("params").value("limit", 0) == 100 &&
                       request->at("params").value("sortKey", std::string{}) == "recency_at" &&
                       request->at("params").value("sortDirection", std::string{}) == "desc" &&
                       !request->at("params").value("useStateDbOnly", true) && !request->at("params").contains("cursor"),
                   "thread refresh follows with one scan-and-repair first page");
            if (request)
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({listedThread()})}, {"nextCursor", "recent-page-2"}}),
                       "thread repair page establishes the reconciled pagination cursor");
            RuntimeAction loadMore{RuntimeActionKind::LoadMoreThreads};
            expect(sendAction(runtime.channels(), std::move(loadMore)), "scroll pagination enters the worker mailbox");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/list" && request->at("params").value("limit", 0) == 100 &&
                       request->at("params").value("sortKey", std::string{}) == "recency_at" &&
                       request->at("params").value("sortDirection", std::string{}) == "desc" &&
                       request->at("params").value("useStateDbOnly", false) &&
                       request->at("params").value("cursor", std::string{}) == "recent-page-2",
                   "scroll pagination follows the repaired cursor through the DB-only path");
            if (request)
                expect(bridge.replyError(*request, -32000, "temporary paging failure"), "a transient page failure is delivered");
            RuntimeAction retryLoadMore{RuntimeActionKind::LoadMoreThreads};
            expect(sendAction(runtime.channels(), std::move(retryLoadMore)), "a failed page cursor can be retried");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/list" &&
                       request->at("params").value("cursor", std::string{}) == "recent-page-2",
                   "retry preserves the failed page cursor");
            if (request)
                expect(bridge.reply(*request, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}),
                       "the retried additional page is delivered");
            expect(!bridge.receiveAppServer(100ms), "pagination stops after the requested final page");

            RuntimeAction catalogs{RuntimeActionKind::RefreshCatalogs};
            catalogs.payload = {{"cwd", Value("/tmp/runtime-dispatch")}};
            expect(sendAction(runtime.channels(), std::move(catalogs)), "catalog refresh enters the worker mailbox");
            std::unordered_map<std::string, std::size_t> methods;
            for (int count = 0; count != 3; ++count) {
                request = bridge.receiveAppServer();
                if (!request)
                    break;
                ++methods[request->value("method", std::string{})];
                if (request->value("method", "") == "mcpServerStatus/list") {
                    expect(request->at("params") == nlohmann::json{{"detail", "full"}, {"limit", 100}},
                           "MCP refresh uses its own protocol parameters");
                } else {
                    expect(request->at("params").value("cwd", std::string{}) == "/tmp/runtime-dispatch",
                           "catalog refresh preserves the newly authored payload");
                }
                expect(bridge.reply(*request, {{"data", nlohmann::json::array()}}), "catalog response is delivered");
            }
            expect(methods == std::unordered_map<std::string, std::size_t>{{"model/list", 1}, {"permissionProfile/list", 1},
                                                                         {"mcpServerStatus/list", 1}},
                   "catalog refresh emits one request for each concrete catalog");
            expect(!bridge.receiveAppServer(100ms), "catalog operations are not duplicated");
            runtime.drainNotifications();
        }

        void mcpCatalogUsesPaginatedAuthoritativeSnapshots(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto refresh = [&] {
                expect(sendAction(runtime.channels(), RuntimeAction{RuntimeActionKind::RefreshCatalogs}),
                       "MCP catalog refresh enters the existing worker");
                std::optional<nlohmann::json> mcp;
                for (int index = 0; index < 3; ++index) {
                    const auto request = bridge.receiveAppServer();
                    expect(request.has_value(), "catalog refresh is delivered");
                    if (request) {
                        if (request->value("method", "") == "mcpServerStatus/list") {
                            mcp = request;
                        } else {
                            expect(bridge.reply(*request, {{"data", nlohmann::json::array()}}), "independent catalog completes");
                        }
                    }
                }
                return mcp;
            };
            const nlohmann::json first{{"name", "showcase-stdio"},
                                       {"runtimeStatus", "connected"},
                                       {"serverInfo", {{"name", "showcase"}, {"version", "test-version"}}},
                                       {"serverCapabilities", {{"resources", {{"subscribe", true}}}}},
                                       {"toolListMeta", {{"revision", 1}}},
                                       {"tools", {{"dynamic.tool", {{"inputSchema", {{"type", "object"}}}}}}},
                                       {"resources", nlohmann::json::array({{{"uri", "showcase://counter"}}})}};
            auto request = refresh();
            if (request) {
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({first})}, {"nextCursor", "mcp-page-2"}}),
                       "first MCP inventory page arrives");
            }
            auto secondPage = bridge.receiveAppServer();
            expect(secondPage && secondPage->value("method", "") == "mcpServerStatus/list" &&
                       secondPage->at("params").value("cursor", "") == "mcp-page-2" &&
                       secondPage->at("params").value("detail", "") == "full",
                   "MCP inventory follows the server cursor without losing full detail");
            if (secondPage) {
                expect(bridge.reply(*secondPage,
                                    {{"data", nlohmann::json::array({{{"name", "showcase-stdio"}, {"environmentId", "remote"}}})},
                                     {"nextCursor", nullptr}}),
                       "second MCP page completes");
            }
            NodeRef retained;
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto catalog = read ? read->find({NodeKind::Catalog, "mcpServer"}) : NodeRef{};
                       const bool complete = catalog && read->childCount(catalog) == 2;
                       if (complete) {
                           retained = read->childAt(catalog, 0);
                       }
                       return complete && read->state(retained)->status == NodeStatus::Connected;
                   }),
                   "servers with the same name in different environments retain distinct catalog identities");
            ui::NodeGraphUiAdapter adapter(runtime.graph());
            std::optional<ui::InspectorSnapshot> inspector;
            expect(waitUntil([&] {
                       inspector = adapter.inspector({}, ui::InspectorProjection::State);
                       return inspector.has_value();
                   }),
                   "MCP inventory reaches the existing Inspector projection");
            const auto state = inspector ? inspector->state.state.dump() : std::string{};
            expect(state.find("test-version") != std::string::npos && state.find("subscribe") != std::string::npos &&
                       state.find("dynamic.tool") != std::string::npos,
                   "Inspector exposes received server identity, capabilities and live definitions");
            request = refresh();
            if (request) {
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({first})}, {"nextCursor", "old-page"}}),
                       "refresh starts a new paginated inventory");
            }
            secondPage = bridge.receiveAppServer();
            expect(secondPage && secondPage->at("params").value("cursor", "") == "old-page", "old continuation remains in flight");
            expect(sendAction(runtime.channels(), RuntimeAction{RuntimeActionKind::RefreshCatalogs}),
                   "new refresh supersedes the in-flight page");
            for (int index = 0; index < 2; ++index) {
                const auto independent = bridge.receiveAppServer();
                expect(independent && independent->value("method", "") != "mcpServerStatus/list", "independent catalogs are not blocked");
                if (independent) {
                    expect(bridge.reply(*independent, {{"data", nlohmann::json::array()}}), "independent refresh completes");
                }
            }
            if (secondPage) {
                expect(bridge.reply(*secondPage, {{"data", nlohmann::json::array({{{"name", "obsolete-server"}}})}}),
                       "obsolete page arrives after refresh invalidation");
            }
            request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "mcpServerStatus/list" && !request->at("params").contains("cursor"),
                   "superseding refresh starts at the first MCP page");
            auto replacement = first;
            replacement["tools"] = nlohmann::json::object();
            replacement["runtimeStatus"] = "disconnected";
            replacement["toolListMeta"]["revision"] = 2;
            if (request) {
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({replacement})}, {"nextCursor", nullptr}}),
                       "latest MCP snapshot removes the tool and other servers");
            }
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto catalog = read ? read->find({NodeKind::Catalog, "mcpServer"}) : NodeRef{};
                       const auto server = retained && read ? read->state(retained) : nullptr;
                       const auto* tools = server ? valueMember(server->fields, "tools") : nullptr;
                       return catalog && read->childCount(catalog) == 1 && read->childAt(catalog, 0) == retained && server &&
                              server->status == NodeStatus::Disconnected && tools &&
                              tools->asObject() && tools->asObject()->empty();
                   }),
                   "latest inventory removes omitted definitions and preserves the surviving server identity");
        }

        void startupListsResolveLineageBeforePublishing(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto browse = [&](const std::string& search, bool refresh = false) {
                RuntimeAction action{RuntimeActionKind::LoadThreadGroup};
                action.payload = *valueFromJson({{"parameters", {{"searchTerm", search}}}, {"refresh", refresh}}).asObject();
                expect(sendAction(runtime.channels(), std::move(action)), "lineage query enters the existing browser scheduler");
            };
            const std::array ids{"startup-origin", "startup-fork", "startup-nested"};
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/thread-lineage.json");
            const auto fixture = nlohmann::json::parse(input);
            const auto data = fixture.at("listed");
            browse("lineage-first");
            const auto first = bridge.receiveAppServer();
            expect(first && bridge.reply(*first, {{"data", data}, {"nextCursor", nullptr}}),
                   "initial list has the real backend's null lineage");
            auto metadata = bridge.receiveAppServer();
            browse("lineage-overlap");
            const auto overlap = bridge.receiveAppServer();
            expect(overlap && overlap->value("method", "") == "thread/list" &&
                       bridge.reply(*overlap, {{"data", data}, {"nextCursor", nullptr}}),
                   "overlapping discovery shares the two-read ceiling");
            expect(!bridge.receiveAppServer(80ms), "overlapping queries do not read the same unknown lineage concurrently");
            for (std::size_t index = 0; index < ids.size(); ++index) {
                expect(metadata && metadata->value("method", "") == "thread/read" &&
                           metadata->at("params").value("threadId", "") == ids[index] &&
                           !metadata->at("params").value("includeTurns", true),
                       "startup discovery reads metadata only, once per listed thread");
                {
                    auto read = runtime.graph().tryRead();
                    const auto thread = read->find({NodeKind::Thread, ids[index]});
                    expect(!thread, "discovery belongs to the pending page and cannot create a temporary thread row");
                }
                if (metadata) {
                    const auto thread = fixture.at("metadata").at(index);
                    expect(bridge.reply(*metadata, {{"thread", thread}}), "metadata provides authoritative fork lineage");
                }
                if (index + 1 < ids.size()) {
                    metadata = bridge.receiveAppServer();
                }
            }
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto root = read ? read->find({NodeKind::Thread, ids[0]}) : NodeRef{};
                       const auto child = read ? read->find({NodeKind::Thread, ids[1]}) : NodeRef{};
                       const auto nested = read ? read->find({NodeKind::Thread, ids[2]}) : NodeRef{};
                       return root && child && nested &&
                              read->related(root, RelationKind::ForkChildThread) == std::vector<NodeRef>{child} &&
                              read->related(child, RelationKind::ForkChildThread) == std::vector<NodeRef>{nested};
                   }),
                   "the first published page has the complete nested fork hierarchy without selecting a thread");
            expect(!bridge.receiveAppServer(80ms), "metadata discovery never requests resume or turn history");
            browse("lineage-first", true);
            const auto refresh = bridge.receiveAppServer();
            expect(refresh && bridge.reply(*refresh, {{"data", data}, {"nextCursor", nullptr}}), "later listings still omit lineage");
            expect(!bridge.receiveAppServer(80ms), "resolved lineage is reused instead of read again on refresh");
            {
                auto read = runtime.graph().tryRead();
                const auto root = read ? read->find({NodeKind::Thread, ids[0]}) : NodeRef{};
                expect(root && read->relatedCount(root, RelationKind::ForkChildThread) == 1,
                       "a later null listing cannot flatten the known fork family");
            }
            const nlohmann::json retryThread{{"id", "startup-retry"}, {"name", "Retry metadata"}, {"forkedFromId", nullptr}};
            browse("lineage-retry");
            auto retryPage = bridge.receiveAppServer();
            expect(retryPage && bridge.reply(*retryPage, {{"data", nlohmann::json::array({retryThread})}}),
                   "retry fixture lists an unknown thread");
            auto failedRead = bridge.receiveAppServer();
            expect(failedRead && bridge.replyError(*failedRead, -32000, "metadata unavailable"),
                   "metadata failure reaches the existing error path");
            expect(waitUntil([&] {
                       return retryPage && operationRetired(runtime.graph(), retryPage->at("id"));
                   }),
                   "failed discovery retires its pending list operation");
            browse("lineage-retry", true);
            retryPage = bridge.receiveAppServer();
            expect(retryPage && bridge.reply(*retryPage, {{"data", nlohmann::json::array({retryThread})}}),
                   "failed metadata discovery can be retried");
            const auto staleRead = bridge.receiveAppServer();
            browse("lineage-retry", true);
            expect(waitUntil([&] {
                       return staleRead && operationRetired(runtime.graph(), staleRead->at("id"));
                   }),
                   "refresh retires discovery before a stale reply arrives");
            expect(staleRead && bridge.reply(*staleRead, {{"thread", retryThread}}), "refresh retires an outstanding metadata reply");
            retryPage = bridge.receiveAppServer();
            {
                auto read = runtime.graph().tryRead();
                expect(read && !read->find({NodeKind::Thread, "startup-retry"}),
                       "failed and superseded metadata cannot publish a temporary row");
            }
            expect(retryPage && bridge.reply(*retryPage, {{"data", nlohmann::json::array({retryThread})}}),
                   "replacement list has its own discovery operation");
            const auto freshRead = bridge.receiveAppServer();
            expect(freshRead && bridge.reply(*freshRead, {{"thread", retryThread}}), "replacement metadata completes successfully");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && static_cast<bool>(read->find({NodeKind::Thread, "startup-retry"}));
                   }),
                   "successful retry publishes the thread");
        }

        void threadOrganisationUsesBoundedAuthoritativeRequests(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto action = [&](RuntimeActionKind kind, nlohmann::json parameters) {
                RuntimeAction request{kind};
                request.payload = *valueFromJson(parameters).asObject();
                expect(sendAction(runtime.channels(), std::move(request)), "organisation action enters worker");
            };
            const nlohmann::json project{{"id", "runtime-project"},
                                         {"name", "Runtime project"},
                                         {"roots", nlohmann::json::array()},
                                         {"metadata", {{"foreign", "retain"}}},
                                         {"position", 0},
                                         {"createdAt", 1},
                                         {"updatedAt", 2}};
            const nlohmann::json section{
                {"id", "runtime-section"}, {"name", "Runtime section"}, {"createdAt", 1}, {"updatedAt", 2}, {"appearance", nullptr}};
            const auto respondPage = [&](const nlohmann::json& request) {
                const auto method = request.value("method", "");
                auto data = nlohmann::json::array();
                if (method == "project/list")
                    data.push_back(project);
                else if (method == "threadSection/list")
                    data.push_back(section);
                else
                    expect(method == "thread/list", "mutation refreshes only organisational lists");
                expect(bridge.reply(request, {{"data", data}, {"nextCursor", nullptr}}), "list reply delivered");
            };
            const auto drainPages = [&] {
                int count = 0;
                while (const auto request = bridge.receiveAppServer(120ms)) {
                    respondPage(*request);
                    if (++count > 12) {
                        expect(false, "mutation must not crawl unopened groups");
                        break;
                    }
                }
            };
            action(RuntimeActionKind::RefreshThreadGroups, nlohmann::json::object());
            auto first = bridge.receiveAppServer();
            auto second = bridge.receiveAppServer();
            expect(first && second && !bridge.receiveAppServer(80ms), "two catalog reads, no eager history or extra reads");
            if (!first || !second)
                return;
            respondPage(*first);
            respondPage(*second);
            expect(static_cast<bool>(findNode(runtime.graph(), {NodeKind::Project, "runtime-project"})) &&
                       static_cast<bool>(findNode(runtime.graph(), {NodeKind::ThreadSection, "runtime-section"})),
                   "catalog replies establish authoritative group entities");

            for (int i = 0; i != 3; ++i)
                action(RuntimeActionKind::LoadThreadGroup,
                       {{"parameters",
                         {{"projectId", "runtime-project"}, {"searchTerm", "query-" + std::to_string(i)}, {"archived", i == 1}}}});
            first = bridge.receiveAppServer();
            second = bridge.receiveAppServer();
            expect(first && second && !bridge.receiveAppServer(80ms), "group reads have an exact two-request ceiling");
            if (!first || !second)
                return;
            expect(first->at("params").value("limit", 0) == 100 && first->at("params").value("useStateDbOnly", false),
                   "group discovery is bounded and never starts a rollout repair");
            auto archived = listedThread();
            archived["id"] = "archived-discovery";
            expect(bridge.reply(*second, {{"data", nlohmann::json::array({archived})}, {"nextCursor", nullptr}}),
                   "archived list response has no per-thread archive flag");
            auto third = bridge.receiveAppServer();
            expect(third && !bridge.receiveAppServer(80ms), "finishing one read admits only the next queued query");
            expect(bridge.reply(*first, {{"data", nlohmann::json::array()}, {"nextCursor", "group-next"}}), "group cursor delivered");
            if (third)
                respondPage(*third);
            const auto metadata = bridge.receiveAppServer();
            expect(metadata && metadata->value("method", "") == "thread/read" &&
                       metadata->at("params").value("threadId", "") == "archived-discovery" &&
                       !metadata->at("params").value("includeTurns", true),
                   "the archived page resolves lineage before publishing its rows");
            if (metadata) {
                expect(bridge.reply(*metadata, {{"thread", archived}}), "archived lineage metadata completes");
            }
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto node = read ? read->find({NodeKind::Thread, "archived-discovery"}) : NodeRef{};
                       return node && boolFromValue(valueMember(read->state(node)->fields, "archived"));
                   }),
                   "archive membership comes from the correlated authoritative list filter");
            action(RuntimeActionKind::LoadThreadGroup,
                   {{"parameters", {{"projectId", "runtime-project"}, {"searchTerm", "query-0"}, {"archived", false}}}});
            auto page = bridge.receiveAppServer();
            expect(page && page->at("params").value("cursor", "") == "group-next", "each group retains its own cursor");
            if (page)
                expect(bridge.replyError(*page, -32000, "retryable"), "group page failure delivered");
            action(RuntimeActionKind::LoadThreadGroup,
                   {{"parameters", {{"projectId", "runtime-project"}, {"searchTerm", "query-0"}, {"archived", false}}}});
            page = bridge.receiveAppServer();
            expect(page && page->at("params").value("cursor", "") == "group-next", "failed group cursor remains retryable");
            if (page)
                respondPage(*page);

            action(RuntimeActionKind::UpdateProject,
                   {{"projectId", "runtime-project"}, {"name", "Renamed"}, {"description", "Description 日本語"}});
            auto request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "project/read", "editing metadata reads latest map before replacement");
            if (!request)
                return;
            auto fresh = project;
            fresh["metadata"]["concurrent-client"] = "new value";
            expect(bridge.reply(*request, {{"project", fresh}}), "fresh project metadata delivered");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "project/update" &&
                       request->at("params").at("metadata") ==
                           nlohmann::json(
                               {{"foreign", "retain"}, {"concurrent-client", "new value"}, {"codexui.description", "Description 日本語"}}),
                   "description update preserves all other clients' metadata keys");
            if (request)
                expect(bridge.reply(*request, {{"project", fresh}}), "project update succeeds");
            drainPages();

            action(RuntimeActionKind::AssignSection, {{"threadId", "runtime-thread"}, {"sectionId", "runtime-section"}});
            request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "thread/section/move",
                   "section assignment uses its exact protocol operation");
            if (request)
                expect(bridge.reply(*request, nlohmann::json::object()), "empty section move acknowledgement delivered");
            drainPages();
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto thread = read ? read->find({NodeKind::Thread, "runtime-thread"}) : NodeRef{};
                       return thread && read->relatedCount(thread, RelationKind::SectionMembership) == 1;
                   }),
                   "empty response applies correlated section membership without a UI "
                   "overlay");

            struct MutationCase {
                RuntimeActionKind kind;
                const char* method;
                nlohmann::json parameters;
                nlohmann::json result;
            };
            auto createdProject = project;
            createdProject["id"] = "created-project";
            auto createdSection = section;
            createdSection["id"] = "created-section";
            auto assignedThread = listedThread();
            assignedThread["projectId"] = "runtime-project";
            const std::vector<MutationCase> mutations{
                {RuntimeActionKind::CreateProject,
                 "project/create",
                 {{"name", "Created"}, {"roots", nlohmann::json::array()}, {"idempotencyKey", "unique-create-operation"}},
                 {{"project", createdProject}}},
                {RuntimeActionKind::MoveProject,
                 "project/move",
                 {{"projectId", "created-project"}, {"beforeProjectId", "runtime-project"}},
                 {{"project", createdProject}}},
                {RuntimeActionKind::AssignProject,
                 "thread/metadata/update",
                 {{"threadId", "runtime-thread"}, {"projectId", "runtime-project"}},
                 {{"thread", assignedThread}}},
                {RuntimeActionKind::CreateSection, "threadSection/create", {{"name", "Created"}}, {{"section", createdSection}}},
                {RuntimeActionKind::UpdateSection,
                 "threadSection/update",
                 {{"sectionId", "created-section"}, {"name", "Renamed"}},
                 {{"section", createdSection}}},
                {RuntimeActionKind::AssignSection,
                 "thread/section/move",
                 {{"threadId", "runtime-thread"}, {"sectionId", nullptr}},
                 nlohmann::json::object()},
                {RuntimeActionKind::DeleteSection, "threadSection/delete", {{"sectionId", "created-section"}}, nlohmann::json::object()},
                {RuntimeActionKind::DeleteProject, "project/delete", {{"projectId", "created-project"}}, nlohmann::json::object()}};
            for (const auto& mutation : mutations) {
                action(mutation.kind, mutation.parameters);
                request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == mutation.method && request->at("params") == mutation.parameters,
                       std::string("exact typed organisational mutation: ") + mutation.method);
                if (request)
                    expect(bridge.reply(*request, mutation.result), "typed organisational result delivered");
                drainPages();
            }

            // A filter abandoned and then recreated must not accept its old reply.
            action(RuntimeActionKind::LoadThreadGroup, {{"parameters", {{"searchTerm", "old"}}}, {"reset", true}, {"refresh", true}});
            auto old = bridge.receiveAppServer();
            action(RuntimeActionKind::LoadThreadGroup, {{"parameters", {{"searchTerm", "new"}}}, {"reset", true}, {"refresh", true}});
            auto current = bridge.receiveAppServer();
            action(RuntimeActionKind::LoadThreadGroup, {{"parameters", {{"searchTerm", "old"}}}, {"reset", true}, {"refresh", true}});
            auto stale = listedThread();
            stale["id"] = "obsolete-query-thread";
            if (old)
                expect(bridge.reply(*old, {{"data", nlohmann::json::array({stale})}, {"nextCursor", nullptr}}),
                       "obsolete result delivered");
            auto recreated = bridge.receiveAppServer();
            expect(recreated && recreated->at("params").value("searchTerm", "") == "old", "recreated query gets its own request identity");
            if (current)
                respondPage(*current);
            if (recreated)
                respondPage(*recreated);
            expect(waitUntil([&] {
                       return recreated && operationRetired(runtime.graph(), recreated->at("id"));
                   }),
                   "recreated request completes");
            {
                auto read = runtime.graph().tryRead();
                expect(read && !read->find({NodeKind::Thread, "obsolete-query-thread"}), "obsolete query data never enters graph");
            }
            expect(bridge.setController("other-controller"), "observer role delivered");
            action(RuntimeActionKind::CreateSection, {{"name", "forbidden"}});
            expect(!bridge.receiveAppServer(150ms), "observer organisation mutation never reaches wire");
            expect(bridge.setController("runtime-test"), "controller role restored");
            action(RuntimeActionKind::LoadThreadGroup,
                   {{"method", "project/list"}, {"refresh", true}, {"parameters", nlohmann::json::object()}});
            request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "project/list", "capability failure is scoped to its catalog");
            if (request)
                expect(bridge.replyError(*request, -32601, "method not found"), "older server rejects project API");
            action(RuntimeActionKind::LoadThreadGroup,
                   {{"method", "project/list"}, {"refresh", true}, {"parameters", nlohmann::json::object()}});
            expect(!bridge.receiveAppServer(120ms), "unsupported catalog does not retry in a loop");
            runtime.drainNotifications();
        }

        void failedWakeUsesBoundedWorkerRecovery(UnixBridge& bridge, RunningRuntime& runtime) {
            RuntimeAction refresh{RuntimeActionKind::RefreshThreads};
            refresh.payload = {{"limit", Value(std::uint64_t{9})}};
            runtime.channels().failNextQtToWorkerWakeForTest();
            const ChannelSendStatus status = runtime.channels().sendRuntimeAction(refresh);
            expect(status == ChannelSendStatus::AcceptedWakeFailed && deliveryGuaranteed(status) && wakeFailed(status) &&
                       runtime.channels().drainQtToWorkerWake().status == EventFd::DrainStatus::Empty,
                   "a failed Qt wake leaves one non-retryable action for timeout "
                   "delivery");

            std::optional<nlohmann::json> request = bridge.receiveAppServer(1500ms);
            expect(request && request->value("method", std::string{}) == "thread/list" && request->at("params").value("limit", 0) == 100 &&
                       request->at("params").value("sortKey", std::string{}) == "recency_at" &&
                       request->at("params").value("sortDirection", std::string{}) == "desc" &&
                       request->at("params").value("useStateDbOnly", false),
                   "the existing worker thread consumes an unwoken action within its "
                   "bounded recovery interval using fixed Recent ordering");
            if (request)
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({listedThread()})}, {"nextCursor", nullptr}}),
                       "the timeout-delivered action completes normally");
            request = bridge.receiveAppServer();
            expect(request && request->value("method", std::string{}) == "thread/list" &&
                       !request->at("params").value("useStateDbOnly", true),
                   "the admitted refresh schedules exactly one repair stage");
            if (request)
                expect(bridge.reply(*request, {{"data", nlohmann::json::array({listedThread()})}, {"nextCursor", nullptr}}),
                       "the repair stage completes after wake recovery");
            expect(!bridge.receiveAppServer(150ms), "wake recovery never duplicates either loading stage");
            runtime.drainNotifications();
        }

        void idleWorkerSleepsBetweenWakeRecoveryChecks(RunningRuntime& runtime) {
            const auto before = runtime.workerCpuTime();
            std::this_thread::sleep_for(350ms);
            const auto after = runtime.workerCpuTime();
            expect(before && after && *after >= *before && *after - *before < 100ms,
                   "an idle worker rearms its mailbox timeout instead of zero-timeout "
                   "polling");
        }

        void reverseInteractionsRespondOnceWithAuthoredData(UnixBridge& bridge, RunningRuntime& runtime) {
            expect(bridge.appServerRequest("approval-runtime",
                                           "item/commandExecution/requestApproval",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "runtime-turn"},
                                            {"itemId", "runtime-command"},
                                            {"command", "printf runtime"},
                                            {"cwd", "/tmp"}}),
                   "approval request reaches CodexBridge");
            const NodeRef approval = findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("approval-runtime").canonical()});
            expect(static_cast<bool>(approval), "reverse approval is represented by its stable interaction node");
            if (approval) {
                NodeAction resolve{approval, NodeActionKind::ResolveInteraction};
                resolve.payload = {{"choice", Value("accept")}};
                expect(sendAction(runtime.channels(), std::move(resolve)), "approval response action enters the worker mailbox");
                const std::optional<nlohmann::json> response = bridge.receiveAppServer();
                expect(response && !response->contains("method") && response->value("id", std::string{}) == "approval-runtime" &&
                           response->at("result").value("decision", std::string{}) == "accept",
                       "approval action emits one typed response with the original id");
                expect(!bridge.receiveAppServer(100ms), "approval response is never dual-sent");
                expect(bridge.appServerNotification("serverRequest/resolved",
                                                    {{"requestId", "approval-runtime"}, {"threadId", "runtime-thread"}}),
                       "provider confirms the response");
                expect(waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           return read && !read->find({NodeKind::Interaction, ProtocolRequestId("approval-runtime").canonical()});
                       }),
                       "accepted response retires the exact interaction");
            }

            expect(bridge.appServerRequest("input-runtime",
                                           "item/tool/requestUserInput",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "runtime-turn"},
                                            {"itemId", "runtime-question"},
                                            {"isBlocking", true},
                                            {"questions", userInputQuestions("question-1")}}),
                   "user-input request reaches CodexBridge");
            const NodeRef input = findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("input-runtime").canonical()});
            expect(static_cast<bool>(input), "reverse user input is represented by its interaction node");
            if (input) {
                NodeAction answer{input, NodeActionKind::ResolveInteraction};
                answer.payload = userInputSubmission("question-1", "yes");
                expect(sendAction(runtime.channels(), std::move(answer)), "user-input response action enters the worker mailbox");
                const std::optional<nlohmann::json> response = bridge.receiveAppServer();
                expect(response && response->value("id", std::string{}) == "input-runtime" &&
                           response->at("result").at("answers").at("question-1").at("answers") == nlohmann::json::array({"yes"}),
                       "user-input response moves only newly authored answers to the wire");
                expect(!bridge.receiveAppServer(100ms), "user-input response is never dual-sent");
                expect(!interactionRetired(runtime.graph(), input), "local transport admission leaves the server outcome pending");
                expect(bridge.send({{"kind", "bridge.diagnostic"},
                                    {"code", "frontend-message-rejected"},
                                    {"details", {{"errorCode", -32005}, {"requestId", "input-runtime"}}}}),
                       "definitive upstream refusal reaches the SDK");
                expect(waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           const auto state = read && read->find(input->id()) == input ? read->state(input) : nullptr;
                           return state && state->status == NodeStatus::Failed && state->fields.contains("retainedResponsePayload");
                       }),
                       "refusal retains the authored answer on its original request");
                expect(!bridge.receiveAppServer(100ms), "upstream refusal never automatically repeats an answer");
                NodeAction retry{input, NodeActionKind::ResolveInteraction};
                retry.payload = userInputSubmission("question-1", "yes");
                expect(sendAction(runtime.channels(), std::move(retry)) && bridge.receiveAppServer() == response,
                       "only explicit retry transmits the answer again");
                expect(bridge.appServerNotification("serverRequest/resolved",
                                                    {{"requestId", "input-runtime"}, {"threadId", "runtime-thread"}}),
                       "the provider resolves the interaction");
                expect(waitUntil([&] {
                           return interactionRetired(runtime.graph(), input);
                       }),
                       "user-input response removes the exact interaction once");
            }
            runtime.drainNotifications();
        }

        void invalidAuthoredReverseResponseNeverReachesWire(UnixBridge& bridge, RunningRuntime& runtime) {
            expect(bridge.appServerRequest("invalid-input-runtime",
                                           "item/tool/requestUserInput",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "runtime-turn"},
                                            {"itemId", "invalid-runtime-question"},
                                            {"isBlocking", true},
                                            {"questions", userInputQuestions("required-question")}}),
                   "invalid-submission fixture reaches CodexBridge");
            const NodeRef interaction =
                findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("invalid-input-runtime").canonical()});
            expect(static_cast<bool>(interaction), "invalid-submission fixture has one exact interaction");
            if (!interaction)
                return;

            const Value::Object malformed = userInputSubmission("unexpected-question", "must remain local");
            NodeAction invalid{interaction, NodeActionKind::ResolveInteraction};
            invalid.payload = malformed;
            expect(sendAction(runtime.channels(), std::move(invalid)), "malformed authored response enters the typed worker mailbox");
            expect(!bridge.receiveAppServer(200ms), "malformed authored response never reaches the wire");
            expect(waitUntil([&] {
                       std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                       if (!read || read->find(interaction->id()) != interaction)
                           return false;
                       const auto state = read->state(interaction);
                       const auto retained = state->fields.find("retainedResponsePayload");
                       const auto revision = state->fields.find("responseRevision");
                       const auto error = state->fields.find("error");
                       return state->status == NodeStatus::Failed && error != state->fields.end() && error->second.asString() &&
                              *error->second.asString() == "The authored pending response is invalid." && retained != state->fields.end() &&
                              retained->second.asObject() && *retained->second.asObject() == malformed && revision != state->fields.end() &&
                              revision->second.asUInt64() && *revision->second.asUInt64() != 0;
                   }),
                   "invalid submission remains exact, recoverable, and authoritatively "
                   "acknowledged");

            NodeAction corrected{interaction, NodeActionKind::ResolveInteraction};
            corrected.payload = userInputSubmission("required-question", "corrected answer");
            expect(sendAction(runtime.channels(), std::move(corrected)), "a deliberate corrected response can reuse the exact interaction");
            const std::optional<nlohmann::json> response = bridge.receiveAppServer();
            expect(response && response->value("id", std::string{}) == "invalid-input-runtime" &&
                       response->at("result").at("answers").at("required-question").at("answers") ==
                           nlohmann::json::array({"corrected answer"}) &&
                       bridge.appServerNotification("serverRequest/resolved",
                                                    {{"requestId", "invalid-input-runtime"}, {"threadId", "runtime-thread"}}) &&
                       waitUntil([&] {
                           return interactionRetired(runtime.graph(), interaction);
                       }),
                   "the corrected authored response is sent once and retires the exact "
                   "interaction");
            expect(!bridge.receiveAppServer(100ms), "invalid-response recovery never duplicates the wire response");
            runtime.drainNotifications();
        }

        void workerRevalidatesCurrentAuthorityAndRetainsResponses(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto graphRoleIs = [&](std::string_view expected) {
                std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                if (!read)
                    return false;
                const NodeRef connection = read->find({NodeKind::Connection, "connection"});
                if (!connection)
                    return false;
                const auto state = read->state(connection);
                const auto role = state->fields.find("role");
                return role != state->fields.end() && role->second.asString() && *role->second.asString() == expected;
            };

            expect(bridge.setController("another-connection") && waitUntil([&] {
                       return graphRoleIs("observer");
                   }),
                   "runtime enters observer role before receiving a reverse request");
            expect(bridge.appServerRequest("observer-input",
                                           "item/tool/requestUserInput",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "observer-turn"},
                                            {"itemId", "observer-question"},
                                            {"isBlocking", true},
                                            {"questions", userInputQuestions("question")}},
                                           "observer"),
                   "observer-delivered reverse request reaches the graph");
            const NodeRef observerInput =
                findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("observer-input").canonical()});
            expect(static_cast<bool>(observerInput), "observer-delivered request has one stable interaction");

            expect(bridge.setController("runtime-test") && waitUntil([&] {
                       return graphRoleIs("controller");
                   }),
                   "the same connection can subsequently claim controller");
            if (observerInput) {
                NodeAction response{observerInput, NodeActionKind::ResolveInteraction};
                response.payload = userInputSubmission("question", "claimed");
                expect(sendAction(runtime.channels(), std::move(response)), "new controller admits the earlier observer request response");
                const std::optional<nlohmann::json> wire = bridge.receiveAppServer();
                expect(wire && wire->value("id", std::string{}) == "observer-input" &&
                           wire->at("result").at("answers").at("question").at("answers") == nlohmann::json::array({"claimed"}),
                       "current controller role, not receipt-time role, authorizes the "
                       "exact response");
            }

            expect(bridge.appServerRequest("lost-control-input",
                                           "item/tool/requestUserInput",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "lost-control-turn"},
                                            {"itemId", "lost-control-question"},
                                            {"isBlocking", true},
                                            {"questions", userInputQuestions("question")}}),
                   "second reverse request arrives while controlled");
            const NodeRef lostControl =
                findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("lost-control-input").canonical()});
            expect(bridge.setController("another-connection") && waitUntil([&] {
                       return graphRoleIs("observer");
                   }),
                   "controller loss is visible before queued action consumption");
            if (lostControl) {
                NodeAction rejected{lostControl, NodeActionKind::ResolveInteraction};
                rejected.payload = userInputSubmission("question", "preserved");
                expect(sendAction(runtime.channels(), std::move(rejected)), "stale Qt response still enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms), "worker revalidation prevents a response after controller loss");
                expect(waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           if (!read)
                               return false;
                           const NodeRef current = read->find(lostControl->id());
                           if (current != lostControl || read->state(current)->status != NodeStatus::Failed)
                               return false;
                           const auto state = read->state(current);
                           const auto retained = state->fields.find("retainedResponsePayload");
                           return retained != state->fields.end() && retained->second.asObject() &&
                                  *retained->second.asObject() == userInputSubmission("question", "preserved");
                       }),
                       "worker rejection keeps the authored answer on the actionable "
                       "interaction for manual recovery");
            }

            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            if (thread) {
                NodeAction rename{thread, NodeActionKind::Rename};
                rename.payload = {{"name", Value("must not leave observer")}};
                expect(sendAction(runtime.channels(), std::move(rename)), "observer thread mutation enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms), "worker current-role validation blocks provider mutations");
            }
            expect(bridge.setController("runtime-test") && waitUntil([&] {
                       return graphRoleIs("controller");
                   }),
                   "runtime restores controller for remaining coverage");
            if (lostControl) {
                NodeAction retry{lostControl, NodeActionKind::ResolveInteraction};
                retry.payload = userInputSubmission("question", "preserved");
                expect(sendAction(runtime.channels(), std::move(retry)), "the user can explicitly resubmit the preserved response");
                const std::optional<nlohmann::json> wire = bridge.receiveAppServer();
                expect(wire && wire->value("id", std::string{}) == "lost-control-input" &&
                           wire->at("result").at("answers").at("question").at("answers") == nlohmann::json::array({"preserved"}) &&
                           bridge.appServerNotification("serverRequest/resolved",
                                                        {{"requestId", "lost-control-input"}, {"threadId", "runtime-thread"}}) &&
                           waitUntil([&] {
                               return interactionRetired(runtime.graph(), lostControl);
                           }),
                       "manual recovery sends exactly once after control is restored");
            }

            expect(bridge.appServerNotification(
                       "turn/started",
                       {{"threadId", "runtime-thread"}, {"turn", {{"id", "already-finished-turn"}, {"status", "inProgress"}}}}),
                   "active turn fixture reaches the worker");
            const NodeRef finishedTurn = findNode(runtime.graph(), scopedTurnNodeId("runtime-thread", "already-finished-turn"));
            expect(bridge.appServerNotification(
                       "turn/completed",
                       {{"threadId", "runtime-thread"}, {"turn", {{"id", "already-finished-turn"}, {"status", "completed"}}}}) &&
                       waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           return read && finishedTurn && read->state(finishedTurn)->status == NodeStatus::Completed;
                       }),
                   "turn fixture is terminal before the stale stop action");
            replyAccountUsage(bridge);
            if (finishedTurn) {
                NodeAction stop{finishedTurn, NodeActionKind::InterruptTurn};
                expect(sendAction(runtime.channels(), std::move(stop)), "stale stop enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms), "worker revalidation blocks interrupt for a non-active turn");
            }

            const auto threadArchived = [&](bool expected) {
                std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                if (!read || !thread)
                    return false;
                const NodeRef current = read->find(thread->id());
                if (current != thread)
                    return false;
                const auto state = read->state(current);
                const auto archived = state->fields.find("archived");
                return archived != state->fields.end() && archived->second.asBool() && *archived->second.asBool() == expected;
            };
            expect(thread && bridge.appServerNotification("thread/archived", {{"threadId", "runtime-thread"}}) && waitUntil([&] {
                       return threadArchived(true);
                   }),
                   "the worker observes an authoritative archive before a queued "
                   "duplicate action");
            if (thread) {
                NodeAction duplicateArchive{thread, NodeActionKind::Archive};
                expect(sendAction(runtime.channels(), std::move(duplicateArchive)),
                       "a now-stale archive action still enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms), "worker lifecycle revalidation blocks duplicate archive");
            }

            expect(
                bridge.appServerNotification(
                    "turn/started", {{"threadId", "runtime-thread"}, {"turn", {{"id", "archived-active-turn"}, {"status", "inProgress"}}}}),
                "an out-of-order active turn can coexist with archived thread state");
            const NodeRef archivedActiveTurn = findNode(runtime.graph(), scopedTurnNodeId("runtime-thread", "archived-active-turn"));
            if (archivedActiveTurn) {
                NodeAction stop{archivedActiveTurn, NodeActionKind::InterruptTurn};
                stop.payload = {{"turnId", Value("stale-payload-turn")}};
                expect(sendAction(runtime.channels(), std::move(stop)), "an archived-thread stop enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms),
                       "worker revalidation prevents archived active state from reaching "
                       "CodexBridge");
            }

            expect(bridge.appServerNotification("thread/unarchived", {{"threadId", "runtime-thread"}}) && waitUntil([&] {
                       return threadArchived(false);
                   }),
                   "the authoritative thread returns to unarchived state");
            if (thread) {
                NodeAction duplicateUnarchive{thread, NodeActionKind::Unarchive};
                expect(sendAction(runtime.channels(), std::move(duplicateUnarchive)),
                       "a now-stale unarchive action still enters the typed mailbox");
                expect(!bridge.receiveAppServer(200ms), "worker lifecycle revalidation blocks duplicate unarchive");
            }
            if (archivedActiveTurn) {
                NodeAction stop{archivedActiveTurn, NodeActionKind::InterruptTurn};
                stop.payload = {{"threadId", Value("stale-payload-thread")}, {"turnId", Value("stale-payload-turn")}};
                expect(sendAction(runtime.channels(), std::move(stop)), "the current unarchived active turn admits a stop action");
                const std::optional<nlohmann::json> request = bridge.receiveAppServer();
                expect(request && request->value("method", std::string{}) == "turn/interrupt" &&
                           request->at("params").value("threadId", std::string{}) == "runtime-thread" &&
                           request->at("params").value("turnId", std::string{}) == "archived-active-turn",
                       "worker addressing replaces stale payload ids with the current "
                       "canonical active-turn address");
                if (request)
                    expect(bridge.reply(*request, nlohmann::json::object()), "the revalidated interrupt response reaches the worker");
            }

            expect(bridge.appServerNotification(
                       "thread/started",
                       {{"thread", {{"id", "removed-action-thread"}, {"name", "Removed before dispatch"}, {"cwd", "/tmp"}}}}),
                   "stale thread-action fixture reaches the graph");
            const NodeRef removedActionThread = findNode(runtime.graph(), {NodeKind::Thread, "removed-action-thread"});
            expect(removedActionThread && bridge.appServerNotification("thread/deleted", {{"threadId", "removed-action-thread"}}) &&
                       waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           return read && !read->find(removedActionThread->id());
                       }),
                   "the worker retires the exact action target before dispatch");
            if (removedActionThread) {
                NodeAction staleRename{removedActionThread, NodeActionKind::Rename};
                staleRename.payload = {{"name", Value("must not reach provider")}};
                expect(sendAction(runtime.channels(), std::move(staleRename)),
                       "a removed target remains safely pinnable in the typed queue");
                expect(!bridge.receiveAppServer(200ms), "worker membership revalidation blocks a removed thread target");
            }

            expect(bridge.send({{"kind", "bridge.controller"},
                                {"controllerConnectionId", "runtime-test"},
                                {"autonomousConnectionIds", nlohmann::json::array({"agent"})}}) &&
                       waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           const auto connection = read ? read->find({NodeKind::Connection, "connection"}) : NodeRef{};
                           const auto state = connection ? read->state(connection) : nullptr;

                           return state && boolFromValue(valueMember(*state, "sharedControl")) &&
                                  exactStringFromValue(valueMember(*state, "role")) == "controller";
                       }),
                   "an autonomous grant preserves interactive access and flags shared prompts");

            expect(bridge.appServerRequest("generation-input",
                                           "item/tool/requestUserInput",
                                           {{"threadId", "runtime-thread"},
                                            {"turnId", "generation-turn"},
                                            {"itemId", "generation-question"},
                                            {"isBlocking", true},
                                            {"questions", userInputQuestions("question")}}),
                   "generation-change request reaches the current graph");
            const NodeRef generationInput =
                findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId("generation-input").canonical()});
            expect(bridge.send({{"kind", "bridge.diagnostic"},
                                {"code", "controller-release-rejected"},
                                {"message", "Please answer the pending app-server requests before handing over control."}}),
                   "handover rejection reaches the runtime");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       const auto notice = read ? read->find({NodeKind::Notice, "local-worker-notice"}) : NodeRef{};
                       return notice &&
                              exactStringFromValue(valueMember(*read->state(notice), "message")).find("answer") != std::string::npos &&
                              generationInput && read->find(generationInput->id()) == generationInput;
                   }),
                   "the controller receives an actionable refusal and keeps the original interaction");
            expect(bridge.setProviderGeneration(2), "a new provider generation reaches the runtime");
            std::size_t refreshes = 0;
            while (refreshes != 9) {
                const std::optional<nlohmann::json> refresh = bridge.receiveAppServer();
                if (!refresh)
                    break;
                nlohmann::json result{{"data", nlohmann::json::array()}};
                if (refresh->value("method", std::string{}) == "thread/list")
                    result["nextCursor"] = nullptr;
                if (refresh->value("method", std::string{}) == "account/usage/read")
                    result = {{"summary", {{"lifetimeTokens", 13000}}}};
                if (refresh->value("method", std::string{}) == "config/read") {
                    expect(refresh->at("params") == nlohmann::json{{"includeLayers", false}},
                           "provider replacement refreshes inherited configuration without workspace overrides");
                    result = {{"config", nlohmann::json::object()}, {"origins", nlohmann::json::object()}};
                }
                if (bridge.reply(*refresh, std::move(result)))
                    ++refreshes;
            }
            expect(refreshes == 9 && generationInput && waitUntil([&] {
                       std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                       if (!read)
                           return false;
                       const NodeRef current = read->find(generationInput->id());
                       if (current != generationInput || read->state(current)->status != NodeStatus::Failed)
                           return false;
                       const auto state = read->state(current);
                       const auto recovery = state->fields.find("recoveryOnly");
                       return recovery != state->fields.end() && recovery->second.asBool() && *recovery->second.asBool();
                   }),
                   "provider replacement keeps the expired interaction as explicit "
                   "response-recovery state");
            if (generationInput) {
                NodeAction response{generationInput, NodeActionKind::ResolveInteraction};
                response.payload = userInputSubmission("question", "generation");
                expect(sendAction(runtime.channels(), std::move(response)),
                       "authored response can reach the worker after generation reset");
                expect(!bridge.receiveAppServer(200ms),
                       "expired-generation response is never sent to the replacement "
                       "provider");
                expect(waitUntil([&] {
                           std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                           if (!read)
                               return false;
                           const NodeRef current = read->find(generationInput->id());
                           if (current != generationInput)
                               return false;
                           const auto state = read->state(current);
                           const auto retained = state->fields.find("retainedResponsePayload");
                           return retained != state->fields.end() && retained->second.asObject() &&
                                  *retained->second.asObject() == userInputSubmission("question", "generation");
                       }),
                       "generation rejection preserves newly authored response data in "
                       "the shared graph");
            }
            runtime.drainNotifications();
        }

        void remainingReverseRequestFamiliesRoundTripExactlyOnce(UnixBridge& bridge, RunningRuntime& runtime) {
            const auto roundTrip = [&](std::string id,
                                       std::string method,
                                       nlohmann::json requestPayload,
                                       Value::Object responsePayload) -> std::optional<nlohmann::json> {
                expect(bridge.appServerRequest(id, method, std::move(requestPayload)), method + " reaches CodexBridge");
                const NodeRef interaction = findNode(runtime.graph(), {NodeKind::Interaction, ProtocolRequestId(id).canonical()});
                expect(static_cast<bool>(interaction), method + " creates its stable interaction node");
                if (!interaction)
                    return std::nullopt;

                NodeAction resolve{interaction, NodeActionKind::ResolveInteraction};
                resolve.payload = std::move(responsePayload);
                expect(sendAction(runtime.channels(), std::move(resolve)), method + " typed response enters the worker mailbox");
                std::optional<nlohmann::json> response = bridge.receiveAppServer();
                expect(response && response->value("id", std::string{}) == id, method + " response preserves the original JSON-RPC id");
                expect(!bridge.receiveAppServer(100ms), method + " response is never dual-sent");
                expect(bridge.appServerNotification("serverRequest/resolved", {{"requestId", id}, {"threadId", "runtime-thread"}}),
                       method + " receives terminal evidence");
                expect(waitUntil([&] {
                           return interactionRetired(runtime.graph(), interaction);
                       }),
                       method + " response removes the exact interaction once");
                return response;
            };

            const nlohmann::json address{{"threadId", "runtime-thread"}, {"turnId", "reverse-turn"}};

            nlohmann::json fileChangeRequest = address;
            fileChangeRequest["itemId"] = "reverse-file-change";
            fileChangeRequest["reason"] = "write the focused test";
            std::optional<nlohmann::json> response = roundTrip(
                "file-change-runtime", "item/fileChange/requestApproval", std::move(fileChangeRequest), {{"choice", Value("accept")}});
            expect(response && response->contains("result") && response->at("result") == nlohmann::json{{"decision", "accept"}},
                   "file-change approval encodes the authored decision exactly");

            nlohmann::json elicitationRequest = address;
            elicitationRequest["serverName"] = "test-mcp";
            elicitationRequest["message"] = "Choose a value";
            elicitationRequest["mode"] = "form";
            elicitationRequest["requestedSchema"] = nlohmann::json{{"type", "object"}};
            response = roundTrip("mcp-runtime",
                                 "mcpServer/elicitation/request",
                                 std::move(elicitationRequest),
                                 {{"choice", Value("accept")},
                                  {"input", Value(Value::Object{{"choice", Value("safe")}})},
                                  {"metadata", Value(Value::Object{{"source", Value("qt")}})}});
            expect(response && response->contains("result") &&
                       response->at("result") ==
                           nlohmann::json{{"action", "accept"}, {"content", {{"choice", "safe"}}}, {"_meta", {{"source", "qt"}}}},
                   "MCP elicitation encodes action, content, and metadata exactly");

            std::ifstream fixtureInput(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/frontend-presentation.json");
            const auto fixture = nlohmann::json::parse(fixtureInput);
            for (const auto& entry : fixture.at("pendingRequestCases")) {
                if (entry.at("id") == "mcp-browser-upload-extension-metadata") {
                    for (const auto& attempt : entry.at("submissions")) {
                        auto request = entry.at("raw");
                        request["threadId"] = "runtime-thread";
                        request["turnId"] = "reverse-turn";
                        response = roundTrip("browser-approval-" + attempt.at("id").get<std::string>(),
                                             "mcpServer/elicitation/request",
                                             std::move(request),
                                             {{"choice", Value(attempt.at("choice").get<std::string>())}});
                        expect(response && response->contains("result") && response->at("result") == attempt.at("expected").at("result"),
                               "MCP approval with extension metadata sends the exact authored response once");
                    }
                }
            }

            const nlohmann::json requestedPermissions{{"fileSystem", {{"read", nlohmann::json::array({"/workspace"})}}},
                                                      {"network", {{"enabled", false}}}};
            nlohmann::json permissionsRequest = address;
            permissionsRequest["itemId"] = "reverse-permissions";
            permissionsRequest["permissions"] = requestedPermissions;
            response = roundTrip(
                "permissions-runtime", "item/permissions/requestApproval", std::move(permissionsRequest), {{"choice", Value("turn")}});
            expect(response && response->contains("result") &&
                       response->at("result") == nlohmann::json{{"permissions", requestedPermissions}, {"scope", "turn"}},
                   "permission approval returns the exact requested permission object "
                   "and authored scope");

            nlohmann::json dynamicToolRequest = address;
            dynamicToolRequest["callId"] = "reverse-dynamic-tool";
            dynamicToolRequest["tool"] = "unsupported_tool";
            dynamicToolRequest["arguments"] = nlohmann::json{{"value", 7}};
            response =
                roundTrip("dynamic-tool-runtime", "item/tool/call", std::move(dynamicToolRequest), {{"choice", Value("unavailable")}});
            expect(response && response->contains("result") &&
                       response->at("result") ==
                           nlohmann::json{
                               {"contentItems",
                                nlohmann::json::array({{{"type", "inputText"}, {"text", "CodexUI does not provide this dynamic tool"}}})},
                               {"success", false}},
                   "dynamic-tool response encodes one explicit failure content item");

            response = roundTrip("auth-refresh-runtime",
                                 "account/chatgptAuthTokens/refresh",
                                 {{"reason", "unauthorized"}},
                                 {{"choice", Value("unsupported")}});
            expect(response && response->contains("error") && response->at("error").value("code", 0) == -32601 &&
                       response->at("error").value("message", std::string{}) == "CodexUI does not support authentication token refresh",
                   "authentication refresh emits the explicit unsupported error");

            response = roundTrip(
                "attestation-runtime", "attestation/generate", {{"challenge", "challenge-value"}}, {{"choice", Value("unsupported")}});
            expect(response && response->contains("error") && response->at("error").value("code", 0) == -32601 &&
                       response->at("error").value("message", std::string{}) == "CodexUI does not support attestation generation",
                   "attestation generation emits the explicit unsupported error");

            response = roundTrip(
                "apply-patch-runtime",
                "applyPatchApproval",
                {{"conversationId", "runtime-thread"}, {"callId", "reverse-apply-patch"}, {"fileChanges", nlohmann::json::object()}},
                {{"choice", Value("denied")}});
            expect(response && response->contains("result") &&
                       response->at("result") == nlohmann::json{{"decision", {{"denied", {{"rejection", "Denied by user"}}}}}},
                   "apply-patch approval derives the typed denial from authored intent");

            response = roundTrip("exec-command-runtime",
                                 "execCommandApproval",
                                 {{"conversationId", "runtime-thread"},
                                  {"callId", "reverse-exec"},
                                  {"command", nlohmann::json::array({"printf", "test"})},
                                  {"cwd", "/tmp"}},
                                 {{"choice", Value("approved_for_session")}});
            expect(response && response->contains("result") &&
                       response->at("result") == nlohmann::json{{"decision", "approved_for_session"}},
                   "exec-command approval maps the authored session decision exactly");

            runtime.drainNotifications();
        }

        void unknownInboundIsRetainedWithoutCorruptingKnownState(UnixBridge& bridge, RunningRuntime& runtime) {
            constexpr std::string_view RequestMethod = "future/runtime-request";
            expect(bridge.appServerRequest(
                       "future-runtime-request", std::string(RequestMethod), {{"threadId", "runtime-thread"}, {"futureValue", 23}}),
                   "unknown inbound request reaches CodexBridge");
            const std::optional<nlohmann::json> rejection = bridge.receiveAppServer();
            expect(rejection && !rejection->contains("method") && rejection->value("id", std::string{}) == "future-runtime-request" &&
                       rejection->contains("error") && rejection->at("error").value("code", 0) == -32601,
                   "CodexBridge automatically rejects an unregistered server request");
            {
                std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
                expect(read && !read->find({NodeKind::Interaction, ProtocolRequestId("future-runtime-request").canonical()}),
                       "unknown server request creates no phantom UI interaction");
            }
            expect(!bridge.receiveAppServer(100ms), "unknown server request is rejected exactly once");

            constexpr std::string_view Method = "future/runtime-event";
            expect(bridge.appServerNotification(
                       std::string(Method),
                       {{"threadId", "runtime-thread"}, {"name", "must-not-overwrite-known-thread"}, {"futureValue", 17}}),
                   "unknown inbound notification reaches CodexBridge's raw hook");

            const std::string unknownId =
                std::to_string(static_cast<unsigned>(ProtocolDirection::ServerNotification)) + ":" + std::string(Method);
            const NodeRef unknown = findNode(runtime.graph(), {NodeKind::UnknownProtocol, unknownId});
            expect(static_cast<bool>(unknown), "unknown inbound notification is retained in the shared graph");

            std::optional<NodeGraph::ReadAccess> read = runtime.graph().tryRead();
            const NodeRef thread = read ? read->find({NodeKind::Thread, "runtime-thread"}) : NodeRef{};
            const auto unknownState = read && unknown ? read->state(unknown) : nullptr;
            const auto threadState = read && thread ? read->state(thread) : nullptr;
            const auto unknownMethod = unknownState ? unknownState->fields.find("method") : Value::Object::const_iterator{};
            const auto knownName = threadState ? threadState->fields.find("name") : Value::Object::const_iterator{};
            expect(unknownState && unknownMethod != unknownState->fields.end() && unknownMethod->second.asString() &&
                       *unknownMethod->second.asString() == Method,
                   "unknown graph state identifies the unrecognized method");
            expect(threadState && knownName != threadState->fields.end() && knownName->second.asString() &&
                       *knownName->second.asString() == "Runtime dispatch",
                   "unknown addressed fields cannot mutate a known thread");
            runtime.drainNotifications();
        }

        void explicitReconnectsControlTheLatestFlow(UnixBridge& bridge, RunningRuntime& runtime) {
            for (const auto kind : {RuntimeActionKind::Reconnect, RuntimeActionKind::Reconnect, RuntimeActionKind::Disconnect}) {
                RuntimeAction action;
                action.kind = kind;
                expect(sendAction(runtime.channels(), std::move(action)), "connection lifecycle action reaches the worker");
                expect(waitUntil([&] {
                           return bridge.peerClosed();
                       }),
                       "terminating the current flow closes the current connection");
                if (kind == RuntimeActionKind::Disconnect) {
                    expect(!bridge.acceptClient(100ms), "manual disconnect does not start another flow");
                    RuntimeAction connect;
                    connect.kind = RuntimeActionKind::Connect;
                    expect(sendAction(runtime.channels(), std::move(connect)), "explicit connect is admitted after flow termination");
                }
                expect(bridge.acceptClient(), "each explicit reconnect or connect starts a fresh working flow");
                runtime.drainNotifications();
            }
        }

        void endpointReconfigurationUsesTheSelectedAddress(UnixBridge& bridge, RunningRuntime& runtime) {
            UnixBridge alternative("-alt");
            expect(alternative.valid(), "the alternative endpoint has its own listener");
            UnixBridge* previous = &bridge;
            for (UnixBridge* next : {&alternative, &bridge}) {
                RuntimeAction configure;
                configure.kind = RuntimeActionKind::ConfigureConnection;
                configure.payload = {{"transport", Value("unix")}, {"path", Value(next->path())}};
                expect(sendAction(runtime.channels(), std::move(configure)),
                       "an endpoint change reaches the existing connection transition");
                expect(waitUntil([&] {
                           return previous->peerClosed();
                       }),
                       "reconfiguration closes the previous endpoint");
                expect(next->acceptClient(), "reconfiguration connects to the new endpoint, including a reused client");
                previous = next;
                runtime.drainNotifications();
            }
        }

        void filesystemRequestsRetainResultsUntilCollected(UnixBridge& bridge, RunningRuntime& runtime) {
            std::uint64_t authority = 0;
            {
                auto read = runtime.graph().tryRead();
                const auto connection = read ? read->find({NodeKind::Connection, "connection"}) : NodeRef{};
                if (connection) {
                    authority = unsignedIntegerFromValue(valueMember(*read->state(connection), "providerAuthorityRevision")).value_or(0);
                }
            }
            const auto result = [&](const std::string& key) {
                auto read = runtime.graph().tryRead();
                const auto node = read ? read->find({NodeKind::Catalog, key}) : NodeRef{};
                return node ? jsonFromValue(Value(read->state(node)->fields)) : nlohmann::json::object();
            };
            for (const auto& method : {"fs/readDirectory", "fs/getMetadata", "fs/writeFile"}) {
                const std::string key = std::string("filesystem:") + method;
                nlohmann::json parameters = {{"path", "/only-on-server/photo.png"}};
                if (std::string_view(method) == "fs/writeFile") {
                    parameters["dataBase64"] = "cGl4ZWxz";
                }
                RuntimeAction action;
                action.kind = RuntimeActionKind::Filesystem;
                action.correlation = key;
                action.payload = objectFromJson({{"method", method}, {"parameters", parameters}, {"authority", authority}});
                expect(sendAction(runtime.channels(), action), "filesystem request enters the existing worker queue");
                const auto request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == method && request->at("params") == parameters,
                       "filesystem request uses the exact app-server wire path and payload");
                if (request) {
                    const auto reply =
                        std::string_view(method) == "fs/readDirectory"
                            ? nlohmann::json{{"entries", {{{"fileName", "photo.png"}, {"isFile", true}, {"isDirectory", false}}}}}
                        : std::string_view(method) == "fs/getMetadata" ? nlohmann::json{{"isFile", true},
                                                                                        {"isDirectory", false},
                                                                                        {"isSymlink", false},
                                                                                        {"createdAtMs", 0},
                                                                                        {"modifiedAtMs", 0}}
                                                                       : nlohmann::json::object();
                    expect(bridge.reply(*request, reply), "filesystem result reaches the real runtime");
                    expect(waitUntil([&] {
                               return result(key).contains("result");
                           }) &&
                               result(key).at("result") == reply,
                           "filesystem results survive until the UI explicitly collects them");
                    expect(operationRetired(runtime.graph(), request->at("id")),
                           "the wire operation is retired without losing the pending UI result");
                }
                action.payload.clear();
                expect(sendAction(runtime.channels(), action) && waitUntil([&] {
                           return result(key).empty();
                       }),
                       "collected filesystem results are removed");
            }
            RuntimeAction stale;
            stale.kind = RuntimeActionKind::Filesystem;
            stale.correlation = "filesystem:stale";
            stale.payload = {{"method", "fs/writeFile"},
                             {"authority", authority + 1},
                             {"parameters", Value::Object{{"path", "/wrong-host"}, {"dataBase64", ""}}}};
            expect(sendAction(runtime.channels(), stale) && waitUntil([&] {
                       return result(stale.correlation).contains("error");
                   }),
                   "a stale server binding is rejected visibly");
            expect(!bridge.receiveAppServer(100ms), "a stale binding cannot write to a replacement server");
            stale.payload.clear();
            expect(sendAction(runtime.channels(), stale), "stale error state is collected");
        }

        void workspaceChangesUseAcknowledgedThreadContext(UnixBridge& bridge, RunningRuntime& runtime) {
            expect(
                bridge.appServerNotification(
                    "thread/started",
                    {{"thread", {{"id", "workspace-wire"}, {"name", "Workspace wire"}, {"cwd", "/old"}, {"status", {{"type", "idle"}}}}}}),
                "workspace fixture reaches the real runtime");
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "workspace-wire"});
            const auto workspace = [&] {
                auto read = runtime.graph().tryRead();
                std::string value;
                if (read && read->live(thread)) {
                    value = exactStringFromValue(valueMember(*read->state(thread), "cwd"));
                }
                return value;
            };
            const auto change = [&](std::string path) {
                NodeAction action{thread, NodeActionKind::ChangeWorkspace};
                action.payload = {{"cwd", std::move(path)}, {"threadId", "decoy"}};
                return sendAction(runtime.channels(), std::move(action));
            };
            expect(change("/remote/not-on-frontend"), "explicit workspace change enters the mailbox");
            const auto request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "thread/settings/update" &&
                       request->at("params") == nlohmann::json{{"threadId", "workspace-wire"}, {"cwd", "/remote/not-on-frontend"}},
                   "one supported request targets the exact thread and ignores payload decoys");
            if (request) {
                expect(change("/duplicate") && !bridge.receiveAppServer(100ms), "workspace changes are single-flight");
                expect(bridge.reply(*request, nlohmann::json::object()), "enqueue acknowledgement is delivered");
                std::this_thread::sleep_for(20ms);
                expect(workspace() == "/old" && !operationRetired(runtime.graph(), request->at("id")),
                       "empty success never authors confirmed cwd and retains pending confirmation");
                expect(change("/duplicate-after-accept") && !bridge.receiveAppServer(100ms),
                       "single-flight extends through authoritative confirmation");
                expect(bridge.appServerNotification(
                           "thread/settings/updated",
                           {{"threadId", "workspace-wire"}, {"threadSettings", {{"cwd", "/remote/not-on-frontend"}}}}),
                       "authoritative workspace event is delivered");
                expect(waitUntil([&] {
                           return workspace() == "/remote/not-on-frontend" && operationRetired(runtime.graph(), request->at("id"));
                       }),
                       "notification confirms workspace and settles its operation");
            }
            expect(change("/failed"), "a settled workspace operation permits another explicit change");
            const auto failed = bridge.receiveAppServer();
            if (failed) {
                expect(bridge.replyError(*failed, -32000, "workspace rejected"), "workspace error reaches runtime");
                expect(waitUntil([&] {
                           return operationRetired(runtime.graph(), failed->at("id"));
                       }) &&
                           workspace() == "/remote/not-on-frontend",
                       "failure retains the confirmed path and retires only its operation");
            }
            expect(bridge.appServerNotification(
                       "thread/status/changed",
                       {{"threadId", "workspace-wire"}, {"status", {{"type", "active"}, {"activeFlags", nlohmann::json::array()}}}}),
                   "active execution context reaches runtime");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && read->state(thread)->status == NodeStatus::Running;
                   }),
                   "active state is observed before admission");
            expect(change("/during-active-turn") && !bridge.receiveAppServer(100ms),
                   "worker rejects workspace changes during active execution");
            expect(bridge.appServerNotification("thread/status/changed", {{"threadId", "workspace-wire"}, {"status", {{"type", "idle"}}}}),
                   "thread returns to idle");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && read->state(thread)->status != NodeStatus::Running;
                   }),
                   "idle transition is observed");
            expect(bridge.appServerNotification("thread/status/changed",
                                                {{"threadId", "workspace-wire"}, {"status", {{"type", "notLoaded"}}}}),
                   "an unselected unloaded thread is reported");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && read->state(thread)->status == NodeStatus::NotLoaded;
                   }),
                   "unloaded context is observed before the change action");
            expect(change("/cold-context"), "cold workspace action is admitted");
            const auto resume = bridge.receiveAppServer();
            expect(resume && resume->value("method", "") == "thread/resume" &&
                       resume->at("params") == nlohmann::json{{"threadId", "workspace-wire"}, {"excludeTurns", true}},
                   "cold workspace changes first resume metadata without authoring cwd or selecting the thread");
            if (resume) {
                expect(change("/duplicate-cold") && !bridge.receiveAppServer(100ms), "cold context loading is single-flight");
                expect(bridge.reply(
                           *resume,
                           {{"thread", {{"id", "workspace-wire"}, {"cwd", "/remote/not-on-frontend"}, {"status", {{"type", "idle"}}}}}}),
                       "cold metadata resume completes");
                const auto changed = bridge.receiveAppServer();
                expect(changed && changed->value("method", "") == "thread/settings/update" &&
                           changed->at("params") == nlohmann::json{{"threadId", "workspace-wire"}, {"cwd", "/cold-context"}},
                       "successful resume continues the exact targeted workspace operation without loading history");
                if (changed) {
                    expect(
                        bridge.reply(*changed, nlohmann::json::object()) &&
                            bridge.appServerNotification("thread/settings/updated",
                                                         {{"threadId", "workspace-wire"}, {"threadSettings", {{"cwd", "/cold-context"}}}}),
                        "cold workspace change receives authoritative confirmation");
                    expect(waitUntil([&] {
                               return workspace() == "/cold-context";
                           }),
                           "cold workspace is confirmed by app-server");
                }
            }
            expect(change("/late"), "pending workspace request precedes thread deletion");
            const auto late = bridge.receiveAppServer();
            if (late) {
                expect(bridge.appServerNotification("thread/deleted", {{"threadId", "workspace-wire"}}), "target deletion reaches runtime");
                expect(waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           return read && !read->live(thread);
                       }),
                       "old exact thread identity retires");
                expect(bridge.appServerNotification("thread/started", {{"thread", {{"id", "workspace-wire"}, {"cwd", "/replacement"}}}}),
                       "a fresh incarnation reuses the canonical id");
                expect(bridge.reply(*late, nlohmann::json::object()), "late old success is delivered");
                const NodeRef replacement = findNode(runtime.graph(), {NodeKind::Thread, "workspace-wire"});
                expect(replacement && replacement != thread && waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           return read && exactStringFromValue(valueMember(*read->state(replacement), "cwd")) == "/replacement";
                       }),
                       "late workspace response cannot change the replacement thread");
            }
            runtime.drainNotifications();
        }

        void inspectionIsLocalToTheActualConversation(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            const auto complete = [&](const std::string& id) {
                expect(bridge.appServerNotification("turn/completed",
                                                    {{"threadId", "runtime-thread"}, {"turn", {{"id", id}, {"status", "completed"}}}}),
                       "a new completed result reaches runtime");
                expect(waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           return read && exactStringFromValue(valueMember(*read->state(thread), "uninspectedResult")) ==
                                              scopedTurnNodeId("runtime-thread", id).canonical;
                       }),
                       "runtime records the exact uninspected result");
                replyAccountUsage(bridge);
                return findNode(runtime.graph(), scopedTurnNodeId("runtime-thread", id));
            };
            const NodeRef first = complete("inspection-first");
            expect(sendAction(runtime.channels(), NodeAction{first, NodeActionKind::InspectThread}),
                   "inspection enters the existing worker mailbox");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && !valueMember(*read->state(thread), "uninspectedResult");
                   }),
                   "runtime dispatch acknowledges the exact result");
            const NodeRef second = complete("inspection-second");
            expect(sendAction(runtime.channels(), NodeAction{first, NodeActionKind::InspectThread}),
                   "a delayed old inspection reaches runtime");
            expect(sendAction(runtime.channels(), NodeAction{second, NodeActionKind::InspectThread}),
                   "the current result can be inspected independently");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && !valueMember(*read->state(thread), "uninspectedResult");
                   }),
                   "the newer result is acknowledged through the same mailbox");
            expect(!bridge.receiveAppServer(100ms), "inspection sends no app-server request");
            runtime.drainNotifications();
        }

        void cachedSettingsRefreshDoesNotReloadHistory(UnixBridge& bridge, RunningRuntime& runtime) {
            const NodeRef thread = findNode(runtime.graph(), {NodeKind::Thread, "runtime-thread"});
            expect(static_cast<bool>(thread), "settings refresh targets the retained thread");
            if (thread) {
                {
                    auto write = runtime.graph().write();
                    const NodeRef connection = write.find({NodeKind::Connection, "connection"});
                    write.setField(thread, "hydrationState", Value("ready"));
                    write.setField(thread, "hydrationConnectionGeneration", *valueMember(*write.state(connection), "connectionGeneration"));
                    static_cast<void>(write.finish());
                }
                expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Hydrate}),
                       "cached selection requests fresh settings");
                const auto request = bridge.receiveAppServer();
                expect(request && request->value("method", "") == "thread/resume" &&
                           request->at("params") == nlohmann::json{{"threadId", "runtime-thread"}, {"excludeTurns", true}},
                       "cached selection sends a metadata-only resume without overrides");
                expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Hydrate}),
                       "repeated cached selection reaches admission");
                expect(!bridge.receiveAppServer(100ms), "settings refresh is single-flight");
                if (request) {
                    expect(bridge.reply(*request,
                                        {{"thread", {{"id", "runtime-thread"}}},
                                         {"model", "restored-model"},
                                         {"reasoningEffort", "high"},
                                         {"approvalPolicy", "never"},
                                         {"sandbox", {{"type", "readOnly"}, {"networkAccess", true}}}}),
                           "app-server supplies effective settings for the retained thread");
                    expect(waitUntil([&] {
                               auto read = runtime.graph().tryRead();
                               bool restored = false;
                               if (read) {
                                   const auto state = read->state(thread);
                                   restored = exactStringFromValue(valueMember(*state, "model")) == "restored-model" &&
                                              exactStringFromValue(valueMember(*state, "reasoningEffort")) == "high" &&
                                              exactStringFromValue(valueMember(*state, "approvalPolicy")) == "never" &&
                                              exactStringFromValue(valueMember(*state, "hydrationState")) == "ready";
                               }
                               return restored;
                           }),
                           "resume settings replace retained values without invalidating history");
                }
                expect(!bridge.receiveAppServer(100ms), "settings refresh does not re-page turns or items");
                expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Hydrate}), "a settled refresh can be retried");
                const auto failed = bridge.receiveAppServer();
                expect(failed && failed->value("method", "") == "thread/resume", "a subsequent selection owns a new settings refresh");
                if (failed) {
                    expect(bridge.replyError(*failed, -32000, "settings unavailable"), "settings refresh failure is delivered");
                    expect(waitUntil([&] {
                               return operationRetired(runtime.graph(), failed->at("id"));
                           }),
                           "failed settings refresh settles its operation");
                }
                expect(!bridge.receiveAppServer(100ms), "failed settings refresh does not reload usable history");
                runtime.drainNotifications();
            }
        }

        void removingTurnsUsesOneAuthoritativeWireOperation(UnixBridge& bridge, RunningRuntime& runtime) {
            const nlohmann::json metadata{
                {"id", "revert-wire"}, {"historyMode", "paginated"}, {"ephemeral", false}, {"status", {{"type", "idle"}}}};
            expect(bridge.appServerNotification("thread/started", {{"thread", metadata}}), "revert fixture reaches runtime");
            const auto thread = findNode(runtime.graph(), {NodeKind::Thread, "revert-wire"});
            expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Hydrate}),
                   "revert fixture is hydrated through public worker path");
            const auto resume = bridge.receiveAppServer();
            expect(resume && resume->value("method", "") == "thread/resume", "revert hydration resumes metadata");
            if (resume) {
                expect(bridge.reply(*resume, {{"thread", metadata}}), "revert metadata is returned");
            }
            const auto page = bridge.receiveAppServer();
            expect(page && page->value("method", "") == "thread/turns/list", "revert hydration requests paginated turns");
            nlohmann::json listed = nlohmann::json::array();
            for (int index = 3; index >= 1; --index) {
                listed.push_back({{"id", "t" + std::to_string(index)}, {"status", "completed"}, {"items", nlohmann::json::array()}});
            }
            if (page) {
                expect(bridge.reply(*page, {{"data", listed}, {"nextCursor", nullptr}}), "three retained turns arrive");
            }
            for (int index = 0; index < 3; ++index) {
                const auto items = bridge.receiveAppServer();
                expect(items && items->value("method", "") == "thread/items/list", "turn items hydrate through bounded path");
                if (items) {
                    expect(bridge.reply(*items, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}), "item hydration completes");
                }
            }
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && read->relatedCount(thread, RelationKind::PendingOperation) == 0;
                   }),
                   "all history work settles before removal");
            const auto turn = findNode(runtime.graph(), scopedTurnNodeId("revert-wire", "t2"));
            expect(sendAction(runtime.channels(), NodeAction{turn, NodeActionKind::RevertTurn}), "turn removal enters worker mailbox");
            const auto request = bridge.receiveAppServer();
            expect(request && request->value("method", "") == "thread/revert" &&
                       request->at("params") == nlohmann::json{{"threadId", "revert-wire"}, {"beforeTurnId", "t2"}},
                   "one inclusive request uses exact turn identity");
            if (request) {
                expect(sendAction(runtime.channels(), NodeAction{turn, NodeActionKind::RevertTurn}) && !bridge.receiveAppServer(100ms),
                       "duplicate removal is rejected at dispatch");
                expect(sendAction(runtime.channels(), NodeAction{thread, NodeActionKind::Delete}) && !bridge.receiveAppServer(100ms),
                       "thread deletion cannot race an admitted history removal");
                NodeAction workspace{thread, NodeActionKind::ChangeWorkspace};
                workspace.payload = {{"cwd", "/unused-during-removal"}};
                expect(sendAction(runtime.channels(), std::move(workspace)) && !bridge.receiveAppServer(100ms),
                       "workspace context cannot change during history removal");
                expect(bridge.reply(
                           *request,
                           {{"thread", metadata}, {"turnsBackwardsCursor", "retained-anchor"}, {"itemsBackwardsCursor", "items-anchor"}}),
                       "server confirms prefix and reload cursors");
                const auto retained = bridge.receiveAppServer();
                expect(retained && retained->value("method", "") == "thread/turns/list" &&
                           retained->at("params").value("cursor", "") == "retained-anchor",
                       "retained history reload uses the exact server anchor");
                expect(bridge.appServerNotification("thread/reverted", {{"threadId", "revert-wire"}}),
                       "trailing notification is delivered");
                if (retained) {
                    expect(bridge.reply(*retained, {{"data", nlohmann::json::array({listed.at(2)})}, {"nextCursor", nullptr}}),
                           "retained prefix is returned");
                    const auto items = bridge.receiveAppServer();
                    expect(items && items->value("method", "") == "thread/items/list", "retained turn items reload");
                    if (items) {
                        expect(bridge.reply(*items, {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}), "retained items finish");
                    }
                }
                expect(waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           return read && read->childCount(thread) == 1 && read->relatedCount(thread, RelationKind::PendingOperation) == 0;
                       }),
                       "authoritative prefix survives and mutation settles");
                expect(!bridge.receiveAppServer(100ms), "response and notification do not duplicate history refresh");
            }
            expect(
                bridge.appServerNotification("thread/status/changed", {{"threadId", "revert-wire"}, {"status", {{"type", "notLoaded"}}}}),
                "a retained thread can become unloaded");
            expect(waitUntil([&] {
                       auto read = runtime.graph().tryRead();
                       return read && read->state(thread)->status == NodeStatus::NotLoaded;
                   }),
                   "unloaded status becomes authoritative before dispatch");
            const auto retainedTurn = findNode(runtime.graph(), scopedTurnNodeId("revert-wire", "t1"));
            expect(sendAction(runtime.channels(), NodeAction{retainedTurn, NodeActionKind::RevertTurn}),
                   "explicit removal of an unloaded thread is admitted");
            const auto reload = bridge.receiveAppServer();
            expect(reload && reload->value("method", "") == "thread/resume" && reload->at("params").value("excludeTurns", false),
                   "unloaded removal resumes metadata before dispatch");
            if (reload) {
                expect(bridge.reply(*reload, {{"thread", metadata}}), "unloaded target resumes successfully");
            }
            const auto rejected = bridge.receiveAppServer();
            expect(rejected && rejected->value("method", "") == "thread/revert" && rejected->at("params").value("beforeTurnId", "") == "t1",
                   "resume revalidates the exact captured turn before removal");
            if (rejected) {
                expect(bridge.replyError(*rejected, -32000, "fixture rejection"), "ordinary removal rejection reaches worker");
                expect(waitUntil([&] {
                           auto read = runtime.graph().tryRead();
                           return read && read->live(retainedTurn) && read->childCount(thread) == 1 &&
                                  read->relatedCount(thread, RelationKind::PendingOperation) == 0 &&
                                  !boolFromValue(valueMember(*read->state(thread), "historyStale"));
                       }),
                       "rejection retains history and retires only the failed operation");
                expect(!bridge.receiveAppServer(100ms), "rejected removal is never automatically resent");
            }
            runtime.drainNotifications();
        }

    } // namespace
} // namespace codexui::codex

int main(int argc, char** argv) {
    auto* configuration = utils::Config::configRoot.newSubCommand<codexui::codex::Configuration>();
    core::SNodeC::init(argc, argv);

    codexui::codex::UnixBridge bridge;
    codexui::codex::expect(bridge.valid(), "test bridge creates a private Unix listener");
    if (!bridge.valid())
        return EXIT_FAILURE;

    codexui::codex::RunningRuntime runtime(*configuration);
    runtime.start();
    const bool ready = codexui::codex::establishProvider(bridge, runtime);
    codexui::codex::expect(ready, "runtime connects and performs one initial provider hydration");
    if (ready) {
        codexui::codex::accountUsageRefreshIsCoalescedAndAccountScoped(bridge, runtime);
        codexui::codex::idleWorkerSleepsBetweenWakeRecoveryChecks(runtime);
        codexui::codex::protocolDiagnosticsPreserveMetadataWithoutPayloads(bridge, runtime);
        codexui::codex::removingTurnsUsesOneAuthoritativeWireOperation(bridge, runtime);
        codexui::codex::inspectionIsLocalToTheActualConversation(bridge, runtime);
        codexui::codex::cachedSettingsRefreshDoesNotReloadHistory(bridge, runtime);
        codexui::codex::workspaceChangesUseAcknowledgedThreadContext(bridge, runtime);
        codexui::codex::filesystemRequestsRetainResultsUntilCollected(bridge, runtime);
        codexui::codex::explicitSubscriptionsPreserveHistory(bridge, runtime);
        codexui::codex::initialDeveloperInstructions(bridge, runtime);
        codexui::codex::instructionEdits(bridge, runtime);
        codexui::codex::directNodeActionsUseOneCorrelatedRequest(bridge, runtime);
        codexui::codex::remainingUiCommandFamiliesUseExactWirePaths(bridge, runtime);
        codexui::codex::itemHistoryHydrationHasAnExactConcurrencyCeiling(bridge, runtime);
        codexui::codex::conversationSnapshotsShareOneAdmissionAuthority(bridge, runtime);
        codexui::codex::firstNavigationDrainsTheExistingHistoryPager(bridge, runtime);
        codexui::codex::staleHistoryFailureIsSemanticallyInert(bridge, runtime);
        codexui::codex::ordinaryThreadPromptStillStartsAndCompletes(bridge, runtime);
        codexui::codex::firstPromptAfterForkStartsANewTurn(bridge, runtime);
        codexui::codex::forksPersistSourceMembership(bridge, runtime);
        codexui::codex::creationAssignsOnlyTheReturnedGroup(bridge, runtime);
        codexui::codex::runtimeRefreshActionsHaveExactRequestCardinality(bridge, runtime);
        codexui::codex::failedWakeUsesBoundedWorkerRecovery(bridge, runtime);
        codexui::codex::reverseInteractionsRespondOnceWithAuthoredData(bridge, runtime);
        codexui::codex::invalidAuthoredReverseResponseNeverReachesWire(bridge, runtime);
        codexui::codex::remainingReverseRequestFamiliesRoundTripExactlyOnce(bridge, runtime);
        codexui::codex::unknownInboundIsRetainedWithoutCorruptingKnownState(bridge, runtime);
        codexui::codex::mcpCatalogUsesPaginatedAuthoritativeSnapshots(bridge, runtime);
        codexui::codex::startupListsResolveLineageBeforePublishing(bridge, runtime);
        codexui::codex::threadOrganisationUsesBoundedAuthoritativeRequests(bridge, runtime);
        codexui::codex::workerRevalidatesCurrentAuthorityAndRetainsResponses(bridge, runtime);
        codexui::codex::explicitReconnectsControlTheLatestFlow(bridge, runtime);
        codexui::codex::endpointReconfigurationUsesTheSelectedAddress(bridge, runtime);
    }
    runtime.channels().failNextQtToWorkerWakeForTest();
    const auto shutdownStarted = std::chrono::steady_clock::now();
    runtime.stop();
    codexui::codex::expect(std::chrono::steady_clock::now() - shutdownStarted < std::chrono::seconds(2),
                           "an unwoken ShutdownRequest is consumed without hanging worker join");
    codexui::codex::expect(bridge.peerClosed(), "shutdown closes the most recently connected flow");

    if (codexui::codex::failures != 0) {
        std::cerr << codexui::codex::failures << " client-runtime dispatch assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "ClientRuntime typed dispatch integration test passed\n";
    return EXIT_SUCCESS;
}
