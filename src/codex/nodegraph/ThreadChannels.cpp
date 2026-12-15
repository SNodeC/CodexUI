// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/nodegraph/ThreadChannels.h"

#include "codex/nodegraph/NodeGraph.h"

#include <utility>
#include <variant>
#include <vector>

namespace codexui::nodegraph {

bool messageAdmitted(ChannelSendStatus status) noexcept {
  return status != ChannelSendStatus::QueueFull;
}

bool deliveryGuaranteed(ChannelSendStatus status) noexcept {
  return messageAdmitted(status);
}

bool wakeFailed(ChannelSendStatus status) noexcept {
  return status == ChannelSendStatus::AcceptedWakeFailed ||
         status == ChannelSendStatus::CoalescedRescanWakeFailed;
}

bool ThreadChannels::valid() const noexcept {
  return !closed_.load(std::memory_order_acquire) && workerToQtWake_.valid() &&
         qtToWorkerWake_.valid();
}

int ThreadChannels::workerToQtEventFd() const noexcept {
  return workerToQtWake_.descriptor();
}

int ThreadChannels::qtToWorkerEventFd() const noexcept {
  return qtToWorkerWake_.descriptor();
}

int ThreadChannels::workerToQtCreationError() const noexcept {
  return workerToQtWake_.creationError();
}

int ThreadChannels::qtToWorkerCreationError() const noexcept {
  return qtToWorkerWake_.creationError();
}

ChannelSendStatus ThreadChannels::sendGraphChanged(GraphChange change) {
    auto status = ChannelSendStatus::QueueFull;
    if (!closed_.load(std::memory_order_acquire)) {
        status = ChannelSendStatus::Accepted;
        if (!change.empty()) {
            if (change.providerAuthorityRevision != 0) {
                pendingProviderAuthorityRevision_.store(change.providerAuthorityRevision, std::memory_order_release);
            }
            const auto references = change.affected.size() + change.removed.size() + change.childListsChanged.size();
            if (references <= MaximumDirectGraphReferences && workerToQt_.sizeApprox() < WorkerToQtCapacity - WorkerToQtReservedSlots &&
                workerToQt_.tryEmplace(std::in_place_type<GraphChanged>,
                                       GraphChanged{change.revision,
                                                    std::move(change.affected),
                                                    std::move(change.removed),
                                                    false,
                                                    std::move(change.childListsChanged),
                                                    change.providerAuthorityRevision})) {
                status = wakeWorkerToQt(false);
            } else {
                requireRescan(change.revision);
                status = wakeWorkerToQt(true);
            }
        }
    }
    return status;
}

EventFd::DrainResult ThreadChannels::drainWorkerToQtWake() const noexcept {
  return workerToQtWake_.drain();
}

bool ThreadChannels::tryReceiveForQt(WorkerToQtMessage &message) {
  const auto receiveQueued = [this, &message] {
    if (!workerToQt_.tryPop(message))
      return false;
    if (const GraphChanged *change = std::get_if<GraphChanged>(&message);
        change && change->providerAuthorityRevision != 0) {
      std::uint64_t pending = pendingProviderAuthorityRevision_.load(
          std::memory_order_acquire);
      while (pending != 0 && pending <= change->providerAuthorityRevision &&
             !pendingProviderAuthorityRevision_.compare_exchange_weak(
                 pending, 0, std::memory_order_acq_rel,
                 std::memory_order_acquire)) {
      }
    }
    return true;
  };
  if (queuedTurnAfterRescan_) {
    queuedTurnAfterRescan_ = false;
    if (receiveQueued())
      return true;
  }
  const std::uint64_t revision =
      rescanRevision_.exchange(0, std::memory_order_acq_rel);
  if (revision != 0) {
    queuedTurnAfterRescan_ = true;
    message = GraphChanged{
        revision, {}, {}, true, {},
        pendingProviderAuthorityRevision_.exchange(
            0, std::memory_order_acq_rel)};
    return true;
  }
  return receiveQueued();
}

ChannelSendStatus ThreadChannels::sendNodeAction(NodeAction &action) {
  if (closed_.load(std::memory_order_acquire))
    return ChannelSendStatus::QueueFull;
  if (qtToWorker_.sizeApprox() >= QtToWorkerCapacity - 1)
    return ChannelSendStatus::QueueFull;
  if (!qtToWorker_.tryEmplace(std::in_place_type<NodeAction>,
                              std::move(action)))
    return ChannelSendStatus::QueueFull;
  return wakeQtToWorker();
}

ChannelSendStatus ThreadChannels::sendRuntimeAction(RuntimeAction &action) {
  if (closed_.load(std::memory_order_acquire))
    return ChannelSendStatus::QueueFull;
  if (qtToWorker_.sizeApprox() >= QtToWorkerCapacity - 1)
    return ChannelSendStatus::QueueFull;
  if (!qtToWorker_.tryEmplace(std::in_place_type<RuntimeAction>,
                              std::move(action)))
    return ChannelSendStatus::QueueFull;
  return wakeQtToWorker();
}

ChannelSendStatus ThreadChannels::sendShutdown(ShutdownRequest &request) {
  if (closed_.load(std::memory_order_acquire))
    return ChannelSendStatus::QueueFull;
  if (!qtToWorker_.tryEmplace(std::in_place_type<ShutdownRequest>,
                              std::move(request)))
    return ChannelSendStatus::QueueFull;
  return wakeQtToWorker();
}

EventFd::DrainResult ThreadChannels::drainQtToWorkerWake() const noexcept {
  return qtToWorkerWake_.drain();
}

bool ThreadChannels::tryReceiveForWorker(QtToWorkerMessage &message) {
  return qtToWorker_.tryPop(message);
}

std::size_t ThreadChannels::workerToQtSizeApprox() const noexcept {
  return workerToQt_.sizeApprox();
}

std::size_t ThreadChannels::qtToWorkerSizeApprox() const noexcept {
  return qtToWorker_.sizeApprox();
}

bool ThreadChannels::rescanPending() const noexcept {
  return rescanRevision_.load(std::memory_order_acquire) != 0;
}

void ThreadChannels::failNextWorkerToQtWakeForTest() noexcept {
  failNextWorkerToQtWake_.store(true, std::memory_order_release);
}

void ThreadChannels::failNextQtToWorkerWakeForTest() noexcept {
  failNextQtToWorkerWake_.store(true, std::memory_order_release);
}

void ThreadChannels::close() noexcept {
  closed_.store(true, std::memory_order_release);
  workerToQtWake_.close();
  qtToWorkerWake_.close();
}

ChannelSendStatus
ThreadChannels::wakeWorkerToQt(bool coalesced) const noexcept {
  if (failNextWorkerToQtWake_.exchange(false, std::memory_order_acq_rel))
    return coalesced ? ChannelSendStatus::CoalescedRescanWakeFailed
                     : ChannelSendStatus::AcceptedWakeFailed;
  const EventFd::NotifyResult wake = workerToQtWake_.notify();
  if (wake.accepted())
    return coalesced ? ChannelSendStatus::CoalescedRescan
                     : ChannelSendStatus::Accepted;
  return coalesced ? ChannelSendStatus::CoalescedRescanWakeFailed
                   : ChannelSendStatus::AcceptedWakeFailed;
}

ChannelSendStatus ThreadChannels::wakeQtToWorker() const noexcept {
  if (failNextQtToWorkerWake_.exchange(false, std::memory_order_acq_rel))
    return ChannelSendStatus::AcceptedWakeFailed;
  return qtToWorkerWake_.notify().accepted()
             ? ChannelSendStatus::Accepted
             : ChannelSendStatus::AcceptedWakeFailed;
}

void ThreadChannels::requireRescan(std::uint64_t revision) noexcept {
  std::uint64_t observed = rescanRevision_.load(std::memory_order_relaxed);
  while (observed < revision &&
         !rescanRevision_.compare_exchange_weak(observed, revision,
                                                std::memory_order_release,
                                                std::memory_order_relaxed)) {
  }
}

} // namespace codexui::nodegraph
