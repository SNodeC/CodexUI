// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/FrontendSession.h"

#include "codex/ClientRuntime.h"
#include "codex/NodeGraphJson.h"
#include "codex/nodegraph/EventFd.h"
#include "codex/nodegraph/Value.h"

#include <QElapsedTimer>
#include <QIODevice>
#include <QPointer>
#include <QSocketNotifier>
#include <QTimer>
#include <QtCore/qobjectdefs.h>
#include <algorithm>
#include <cerrno>
#include <map>
#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <qnamespace.h>
#include <qobject.h>
#include <qtypes.h>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

namespace codexui::codex {

FrontendSession::FrontendSession(Configuration &configuration)
    : configuration(configuration) {
  if (!channels.valid()) {
    const int error = channels.workerToQtCreationError() != 0
                          ? channels.workerToQtCreationError()
                          : channels.qtToWorkerCreationError();
    throw std::system_error(error != 0 ? error : EIO, std::generic_category(),
                            "unable to create CodexUI eventfds");
  }

  workerNotifier = std::make_unique<QSocketNotifier>(
      channels.workerToQtEventFd(), QSocketNotifier::Read);
  QObject::connect(workerNotifier.get(), &QSocketNotifier::activated,
                   workerNotifier.get(), [this] { drainWorkerMessages(); });
  workerWakeRecoveryTimer = std::make_unique<QTimer>();
  workerWakeRecoveryTimer->setInterval(100);
  QObject::connect(workerWakeRecoveryTimer.get(), &QTimer::timeout,
                   workerWakeRecoveryTimer.get(), [this] {
                     if (!stopping &&
                         (channels.workerToQtSizeApprox() != 0 ||
                          channels.rescanPending() ||
                          workerResult.load(std::memory_order_acquire)))
                       drainWorkerMessages();
                   });
  workerWakeRecoveryTimer->start();
}

FrontendSession::~FrontendSession() { shutdown(); }

void FrontendSession::start(bool connectBridge) {
    if (!started && !stopping) {
        started = true;
        clientThread = std::thread([this, connectBridge] {
            workerResult.store(runClientRuntime(configuration, graph, channels, connectBridge), std::memory_order_release);
        });
    }
}

void FrontendSession::wait() {
    if (clientThread.joinable()) {
        clientThread.join();
    }
}

int FrontendSession::shutdown() {
    if (!stopping) {
        stopping = true;
        if (workerNotifier) {
            workerNotifier->setEnabled(false);
        }
        if (workerWakeRecoveryTimer) {
            workerWakeRecoveryTimer->stop();
        }
        // The worker is the sole consumer. Retry until FIFO admission or worker exit.
        nodegraph::ShutdownRequest request;
        while (started && !workerResult.load(std::memory_order_acquire) && !nodegraph::deliveryGuaranteed(channels.sendShutdown(request))) {
            std::this_thread::yield();
        }
        wait();
        workerNotifier.reset();
        workerWakeRecoveryTimer.reset();
        channels.close();
    }
    return workerResult.load(std::memory_order_acquire).value_or(0);
}

FrontendSession::Filesystem FrontendSession::filesystemAccess() {
    std::uint64_t authority = 0;
    bool readable = false;
    if (auto read = graph.tryRead()) {
        readable = true;
        if (auto connection = read->find({nodegraph::NodeKind::Connection, "connection"})) {
            authority = nodegraph::unsignedIntegerFromValue(nodegraph::valueMember(*read->state(connection), "providerAuthorityRevision"))
                            .value_or(0);
        }
    }
    return [this, authority, readable](QObject* receiver, std::string method, nlohmann::json parameters, FilesystemCompletion completed) {
        const auto key = "filesystem:" + std::to_string(nextUiActionCorrelation++);
        nodegraph::RuntimeAction action{
            nodegraph::RuntimeActionKind::Filesystem,
            {{"method", method}, {"authority", authority}, {"parameters", *valueFromJson(parameters).asObject()}},
            key,
            {},
            {}};
        if (readable && nodegraph::messageAdmitted(channels.sendRuntimeAction(action))) {
            filesystemRequests.emplace(key,
                                       std::make_pair(authority,
                                                      [receiver = QPointer<QObject>(receiver),
                                                       completed = std::move(completed)](nlohmann::json result, std::string error) {
                                                          if (receiver) {
                                                              completed(std::move(result), std::move(error));
                                                          }
                                                      }));
        } else {
            completed({}, "Filesystem request was not admitted; try again.");
        }
    };
}

bool FrontendSession::deliverFilesystem() {
    std::vector<std::pair<FilesystemCompletion, nlohmann::json>> ready;
    bool available = filesystemRequests.empty();
    if (!available) {
        auto read = graph.tryRead();
        available = bool(read);
        if (read) {
            auto connection = read->find({nodegraph::NodeKind::Connection, "connection"});
            const auto authority =
                connection
                    ? nodegraph::unsignedIntegerFromValue(nodegraph::valueMember(*read->state(connection), "providerAuthorityRevision"))
                          .value_or(0)
                    : 0;
            for (auto it = filesystemRequests.begin(); it != filesystemRequests.end();) {
                const auto result = read->find({nodegraph::NodeKind::Catalog, it->first});
                nlohmann::json fields = result ? jsonFromValue(nodegraph::Value(read->state(result)->fields)) : nlohmann::json::object();
                if (it->second.first != authority || workerResult.load(std::memory_order_acquire)) {
                    fields = {{"error", "App-server changed; select the file again."}};
                }
                if (!fields.empty() && !fields.value("pending", false)) {
                    nodegraph::RuntimeAction release{nodegraph::RuntimeActionKind::Filesystem, {}, it->first, {}, {}};
                    if (workerResult.load(std::memory_order_acquire) || nodegraph::messageAdmitted(channels.sendRuntimeAction(release))) {
                        ready.emplace_back(std::move(it->second.second), std::move(fields));
                        it = filesystemRequests.erase(it);
                    } else {
                        available = false;
                        ++it;
                    }
                } else {
                    ++it;
                }
            }
        }
    }
    for (auto& [completed, fields] : ready) {
        completed(fields.value("result", nlohmann::json::object()), fields.value("error", ""));
    }
    return available;
}

void FrontendSession::setRuntimeStoppedHandler(RuntimeStoppedHandler handler) {
  runtimeStoppedHandler = std::move(handler);
}

void FrontendSession::manage(QIODevice* socket) {
    if (manager && manager->isOpen()) {
        socket->close();
    } else {
        manager = socket;
        QObject::connect(socket, &QObject::destroyed, workerNotifier.get(), [this, socket] {
            if (manager == socket) {
                manager = nullptr;
            }
        });
        managerState.clear();
        const auto receive = [this, socket] {
            while (socket->canReadLine() && socket->isOpen()) {
                const auto request = nlohmann::json::parse(socket->readLine().toStdString(), nullptr, false);
                nodegraph::RuntimeAction action{nodegraph::RuntimeActionKind::Account, {}, {}, {}, {}};
                if (request.is_object()) {
                    action.payload = objectFromJson(request);
                }
                if (action.payload.empty() || !nodegraph::messageAdmitted(sendRuntimeAction(action))) {
                    socket->close();
                }
            }
            if (socket->bytesAvailable() >= 65536) {
                socket->close();
            }
        };
        QObject::connect(socket, &QIODevice::readyRead, workerNotifier.get(), receive);
        reportReadiness();
        receive();
    }
}

void FrontendSession::sendManagerLine(const std::string& line) {
    if (manager && manager->isOpen()) {
        if (line.empty() || manager->bytesToWrite() + line.size() > 1048576 ||
            manager->write(line.data(), line.size()) != static_cast<qint64>(line.size())) {
            manager->close();
        }
    }
}

void FrontendSession::reportReadiness() {
    if (manager && manager->isOpen()) {
        auto read = graph.tryRead();
        if (!read) {
            scheduleWorkerMessageDrain();
        } else if (const auto ref = read->find({nodegraph::NodeKind::Connection, "connection"})) {
            const auto& state = *read->state(ref);
            const auto* settings = nodegraph::valueMember(state, "settings");
            const auto selected = nodegraph::exactStringFromValue(settings ? settings->find("selected") : nullptr);
            if (selected == "stdio") {
                const auto field = [&](const char* key) {
                    return nodegraph::exactStringFromValue(nodegraph::valueMember(state, key));
                };
                auto provider = field("providerState");
                const nlohmann::json status{
                    {"kind", "bridge.provider"},
                    {"state", provider.empty() ? field("transportState") : provider},
                    {"controller", field("role") == "controller"},
                    {"authority",
                     nodegraph::unsignedIntegerFromValue(nodegraph::valueMember(state, "providerAuthorityRevision")).value_or(0)}};
                read.reset();
                const auto line = status.dump() + '\n';
                if (line != managerState) {
                    managerState = line;
                    sendManagerLine(line);
                }
            } else if (!selected.empty()) {
                manager->close();
            }
        }
    }
}

void FrontendSession::setGraphChangedHandler(GraphChangedHandler handler) {
  graphChangedHandler = std::move(handler);
}

void FrontendSession::setProtocolDiagnosticHandler(
    ProtocolDiagnosticHandler handler) {
  protocolDiagnosticHandler = std::move(handler);
}

const nodegraph::NodeGraph &FrontendSession::nodeGraph() const noexcept {
  return graph;
}

bool FrontendSession::graphDeliveryQuiescent() const noexcept {
  return deferredGraphChanges.empty() && channels.workerToQtSizeApprox() == 0 &&
         !channels.rescanPending() && !rescanRetirementPending;
}

nodegraph::ChannelSendStatus FrontendSession::sendNodeAction(nodegraph::NodeAction& action) {
    auto status = nodegraph::ChannelSendStatus::QueueFull;
    if (!stopping && !workerResult.load(std::memory_order_acquire)) {
        const bool assignedCorrelation = action.correlation.empty();
        if (assignedCorrelation) {
            action.correlation = "ui-action-" + std::to_string(nextUiActionCorrelation++);
        }
        status = channels.sendNodeAction(action);
        if (status == nodegraph::ChannelSendStatus::QueueFull) {
            if (assignedCorrelation) {
                action.correlation.clear();
            }
            if (action.kind == nodegraph::NodeActionKind::PromptMaterialized) {
                queueNodeAcknowledgement(std::move(action));
                scheduleWorkerMessageDrain();
                status = nodegraph::ChannelSendStatus::Accepted;
            }
        }
    }
    return status;
}

nodegraph::ChannelSendStatus FrontendSession::sendRuntimeAction(nodegraph::RuntimeAction& action) {
    auto status = nodegraph::ChannelSendStatus::QueueFull;
    if (!stopping && !workerResult.load(std::memory_order_acquire)) {
        const bool assignedCorrelation = action.correlation.empty();
        if (assignedCorrelation) {
            action.correlation = "ui-action-" + std::to_string(nextUiActionCorrelation++);
        }
        status = channels.sendRuntimeAction(action);
        if (status == nodegraph::ChannelSendStatus::QueueFull && assignedCorrelation) {
            action.correlation.clear();
        }
    }
    return status;
}

void FrontendSession::acknowledgeInspection(const nodegraph::NodeRef& completedTurn) {
    queueNodeAcknowledgement({completedTurn, nodegraph::NodeActionKind::InspectThread, {}, {}, {}, {}});
    flushNodeAcknowledgements();
    if (!pendingNodeAcknowledgements.empty()) {
        scheduleWorkerMessageDrain();
    }
}

void FrontendSession::acknowledgeUiDetached(
    std::span<const nodegraph::NodeRef> nodes) {
  queueRetirementAcknowledgements(nodes);
  if (!pendingNodeAcknowledgements.empty())
    scheduleWorkerMessageDrain();
}

void FrontendSession::drainWorkerMessages() {
  if (stopping)
    return;

  const nodegraph::EventFd::DrainResult wake = channels.drainWorkerToQtWake();
  if (!wake.accepted()) {
    if (workerNotifier)
      workerNotifier->setEnabled(false);
    // The application quit path calls shutdown(), which uses the independently
    // owned Qt-to-worker eventfd before joining the worker.
    notifyRuntimeStopped();
    return;
  }
  if (rescanRetirementPending)
    collectRescanRetirements();

  constexpr std::size_t MaximumMessagesPerPass = 128;
  constexpr qint64 MaximumDrainMilliseconds = 2;
  QElapsedTimer drainBudget;
  drainBudget.start();
  std::size_t processed = 0;
  nodegraph::WorkerToQtMessage message;
  while (processed < MaximumMessagesPerPass &&
         (processed == 0 || drainBudget.elapsed() < MaximumDrainMilliseconds) &&
         (!deferredGraphChanges.empty() || channels.tryReceiveForQt(message))) {
    if (!deferredGraphChanges.empty()) {
      message = std::move(deferredGraphChanges.front());
      deferredGraphChanges.pop_front();
    }
    ++processed;
    std::visit(
        [this](auto &payload) {
          using Message = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Message, nodegraph::GraphChanged>) {
              if (!deliverFilesystem()) {
                  deferredGraphChanges.push_front(std::move(payload));
              } else {
                  if (graphChangedHandler) {
                      try {
                          if (!graphChangedHandler(payload))
                              deferredGraphChanges.push_front(std::move(payload));
                      } catch (...) {
                      }
                  }
                  if (!graphChangedHandler)
                      queueRetirementAcknowledgements(payload.removed);
                  if (payload.rescanRequired) {
                      requireRescanRetirementCollection();
                      collectRescanRetirements();
                  }
              }
          } else if constexpr (std::is_same_v<
                                   Message, nodegraph::ProtocolDiagnostic>) {
            if (protocolDiagnosticHandler) {
              try {
                protocolDiagnosticHandler(payload);
              } catch (...) {
              }
            }
          } else if constexpr (std::is_same_v<Message, nodegraph::AccountEvent>) {
              sendManagerLine(payload.line);
          } else {
            notifyRuntimeStopped();
          }
        },
        message);
    if (!deferredGraphChanges.empty())
      break;
  }

  // A synthesized rescan is deliberately delivered ahead of older queued
  // notifications. Keep retired nodes graph-readable until that entire older
  // backlog has passed Qt; queued NodeRefs alone pin lifetime but do not keep
  // ReadAccess membership after releaseRetired().
  reportReadiness();
  const bool workerBacklogDrained = graphDeliveryQuiescent();
  if (workerBacklogDrained && !rescanRetirementPending)
    flushNodeAcknowledgements();
  if (workerResult.load(std::memory_order_acquire)) {
    notifyRuntimeStopped();
  }
  if (!workerBacklogDrained || rescanRetirementPending ||
      !pendingNodeAcknowledgements.empty())
    scheduleWorkerMessageDrain();
}

void FrontendSession::scheduleWorkerMessageDrain() {
  if (workerDrainScheduled || stopping)
    return;
  workerDrainScheduled = true;
  // Yield through at least one native event-dispatch turn between backlog
  // slices so wheel, key, paint, and socket events cannot be starved by a
  // self-replenishing zero-delay drain loop.
  QTimer::singleShot(1, Qt::PreciseTimer, workerNotifier.get(), [this] {
    workerDrainScheduled = false;
    drainWorkerMessages();
  });
}

void FrontendSession::requireRescanRetirementCollection() {
  if (!rescanRetirementPending) {
    retirementScanOffset = 0;
    retirementScanGenerationKnown = false;
  }
  rescanRetirementPending = true;
}

void FrontendSession::collectRescanRetirements() {
  constexpr std::size_t MaximumRetirementsPerPass = 64;
  auto read = graph.tryRead();
  if (!read) {
    scheduleWorkerMessageDrain();
    return;
  }

  const std::uint64_t orderGeneration = read->retiredOrderGeneration();
  if (!retirementScanGenerationKnown ||
      orderGeneration != retirementScanOrderGeneration) {
    retirementScanOffset = 0;
    retirementScanOrderGeneration = orderGeneration;
    retirementScanGenerationKnown = true;
  }

  const std::size_t count = read->retiredCount();
  retirementScanOffset = std::min(retirementScanOffset, count);
  const std::size_t end =
      std::min(count, retirementScanOffset + MaximumRetirementsPerPass);
  std::vector<nodegraph::NodeRef> retired;
  retired.reserve(end - retirementScanOffset);
  for (std::size_t index = retirementScanOffset; index < end; ++index)
    retired.emplace_back(read->retiredAt(index));
  const std::uint64_t revision = read->revision();
  std::uint64_t providerAuthorityRevision = 0;
  if (const nodegraph::NodeRef connection =
          read->find({nodegraph::NodeKind::Connection, "connection"})) {
    const auto state = read->state(connection);
    providerAuthorityRevision =
        nodegraph::unsignedIntegerFromValue(
            nodegraph::valueMember(*state, "providerAuthorityRevision"))
            .value_or(0);
  }
  std::vector<nodegraph::NodeRef> providerRetired;
  std::vector<nodegraph::NodeRef> ordinaryRetired;
  providerRetired.reserve(retired.size());
  ordinaryRetired.reserve(retired.size());
  for (const nodegraph::NodeRef &node : retired) {
    std::vector<nodegraph::NodeRef> &destination =
        providerAuthorityRevision != 0 &&
                read->changedRevision(node) <= providerAuthorityRevision
            ? providerRetired
            : ordinaryRetired;
    destination.emplace_back(node);
  }
  const bool complete = end == count;
  read.reset();

  if (graphChangedHandler) {
    const auto notify = [this,
                         revision](const std::vector<nodegraph::NodeRef> &nodes,
                                   std::uint64_t authorityRevision) {
      if (nodes.empty())
        return;
      try {
        nodegraph::GraphChanged change{
            revision, {}, nodes, false, {}, authorityRevision};
        if (!graphChangedHandler(change))
          deferredGraphChanges.push_back(std::move(change));
      } catch (...) {
      }
    };
    notify(providerRetired, providerAuthorityRevision);
    notify(ordinaryRetired, 0);
  }
  if (!graphChangedHandler)
    queueRetirementAcknowledgements(retired);

  if (!complete) {
    retirementScanOffset = end;
    return;
  }

  retirementScanOffset = 0;
  rescanRetirementPending = false;
  retirementScanGenerationKnown = false;
}

void FrontendSession::queueRetirementAcknowledgements(
    std::span<const nodegraph::NodeRef> nodes) {
  for (const nodegraph::NodeRef &node : nodes) {
    if (!node)
      continue;
    queueNodeAcknowledgement(
        {node, nodegraph::NodeActionKind::UiDetached, {}, {}, {}, {}});
  }
}

void FrontendSession::queueNodeAcknowledgement(nodegraph::NodeAction action) {
    const bool inspection = action.kind == nodegraph::NodeActionKind::InspectThread;
    if (action.target) {
        const std::uint8_t kind = inspection ? 4 : action.kind == nodegraph::NodeActionKind::UiDetached ? 2 : 1;
        const auto [position, inserted] = pendingNodeAcknowledgementKinds.try_emplace(action.target.get(), 0);
        const std::uint8_t previous = position->second;
        if ((previous & kind) == 0) {
            position->second |= kind;
            try {
                pendingNodeAcknowledgements.push_back(std::move(action));
            } catch (...) {
                if (inserted) {
                    pendingNodeAcknowledgementKinds.erase(position);
                } else {
                    position->second = previous;
                }
                throw;
            }
        }
    }
}

void FrontendSession::flushNodeAcknowledgements() {
  constexpr std::size_t MaximumAcknowledgementsPerPass = 64;
  std::size_t processed = 0;
  while (!pendingNodeAcknowledgements.empty() &&
         processed < MaximumAcknowledgementsPerPass) {
    nodegraph::NodeAction &action = pendingNodeAcknowledgements.back();
    const bool inspection = action.kind == nodegraph::NodeActionKind::InspectThread;
    nodegraph::Node* const target = action.target.get();
    const std::uint8_t kind = inspection ? 4 : action.kind == nodegraph::NodeActionKind::UiDetached ? 2 : 1;
    const nodegraph::ChannelSendStatus status = channels.sendNodeAction(action);
    if (!nodegraph::deliveryGuaranteed(status))
      return;
    pendingNodeAcknowledgements.pop_back();
    if (auto pending = pendingNodeAcknowledgementKinds.find(target);
        pending != pendingNodeAcknowledgementKinds.end()) {
      pending->second &= static_cast<std::uint8_t>(~kind);
      if (pending->second == 0)
        pendingNodeAcknowledgementKinds.erase(pending);
    }
    ++processed;
  }
}

void FrontendSession::notifyRuntimeStopped() noexcept {
  if (runtimeStopReported)
    return;
  runtimeStopReported = true;
  static_cast<void>(deliverFilesystem());
  if (runtimeStoppedHandler) {
    try {
      runtimeStoppedHandler();
    } catch (...) {
    }
  }
}

} // namespace codexui::codex
