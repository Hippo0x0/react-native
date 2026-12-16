/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MountingCoordinator.h"

#include <cxxreact/TraceSection.h>
#include <react/debug/react_native_assert.h>
#include <react/featureflags/ReactNativeFeatureFlags.h>
#include <react/renderer/mounting/ShadowViewMutation.h>
#include <react/renderer/mounting/SpeculativePreDiff.h>
#include <react/utils/LowPriorityExecutor.h>
#include <chrono>
#include <condition_variable>
#include "updateMountedFlag.h"

#ifdef RN_SHADOW_TREE_INTROSPECTION
#include <glog/logging.h>
#include <sstream>
#endif

namespace facebook::react {

namespace {

std::atomic<int> gActiveScrollingCount{0};
std::atomic<uint64_t> gLastScrollActivityNs{0};
constexpr uint64_t kScrollActivityWindowNs = 450ULL * 1000ULL * 1000ULL; // 450ms

inline uint64_t monotonicNowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

struct DeferredRevisionCleanup {
  std::optional<ShadowTreeRevision> revision;
  ~DeferredRevisionCleanup() {
    if (!revision.has_value()) {
      return;
    }
    if (ReactNativeFeatureFlags::enableDestroyShadowTreeRevisionAsync() ||
        SpeculativePreDiff::isActivelyScrolling()) {
      LowPriorityExecutor::execute(
          [toDelete = std::move(*revision)]() mutable {});
    }
  }
};

} // namespace

MountingCoordinator::MountingCoordinator(const ShadowTreeRevision& baseRevision)
    : surfaceId_(baseRevision.rootShadowNode->getSurfaceId()),
      baseRevision_(baseRevision),
      telemetryController_(*this) {
#ifdef RN_SHADOW_TREE_INTROSPECTION
  stubViewTree_ = buildStubViewTreeWithoutUsingDifferentiator(
      *baseRevision_.rootShadowNode);
#endif
}

SurfaceId MountingCoordinator::getSurfaceId() const {
  return surfaceId_;
}

void MountingCoordinator::push(ShadowTreeRevision revision) const {
  DeferredRevisionCleanup deferredDestroy;
  {
    std::scoped_lock lock(mutex_);

    // ShadowTree releases its commit lock before pushing. Another thread may
    // already have diffed a newer revision, even when lastRevision_ is empty.
    // Never recreate removed views by diffing backwards from that newer base.
    if (revision.number < baseRevision_.number) {
      deferredDestroy.revision = std::move(revision);
      return;
    }

    react_native_assert(
        !lastRevision_.has_value() || revision.number != lastRevision_->number);

    if (!lastRevision_.has_value() || lastRevision_->number < revision.number) {
      if (lastRevision_.has_value()) {
        deferredDestroy.revision = std::move(*lastRevision_);
      }
      lastRevision_ = std::move(revision);
    } else {
      deferredDestroy.revision = std::move(revision);
    }
  }

  signal_.notify_all();
}

void MountingCoordinator::revoke() const {
  revoked_.store(true, std::memory_order_release);
  std::unique_lock<std::shared_mutex> revokeLock(revokeMutex_);
  std::scoped_lock lock(mutex_);
  // We have two goals here.
  // 1. We need to stop retaining `ShadowNode`s to not prolong their lifetime
  // to prevent them from overliving `ComponentDescriptor`s.
  // 2. A possible call to `pullTransaction()` should return empty optional.
  baseRevision_.rootShadowNode.reset();
  lastRevision_.reset();
  preDiffCache_.reset();
  preDiffScheduled_.store(false, std::memory_order_seq_cst);
}

bool MountingCoordinator::waitForTransaction(
    std::chrono::duration<double> timeout) const {
  std::unique_lock<std::mutex> lock(mutex_);
  return signal_.wait_for(
      lock, timeout, [this]() { return lastRevision_.has_value(); });
}

std::optional<MountingTransaction> MountingCoordinator::pullTransaction(
    bool willPerformAsynchronously) const {
  TraceSection section("MountingCoordinator::pullTransaction");

  DeferredRevisionCleanup deferredDestroy;
  std::scoped_lock lock(mutex_);

  auto transaction = std::optional<MountingTransaction>{};

  // Base case
  if (lastRevision_.has_value()) {
    number_++;

    auto telemetry = lastRevision_->telemetry;

    telemetry.willDiff();

    ShadowViewMutation::List mutations;
    if (preDiffCache_.has_value() &&
        preDiffCache_->baseRevisionNumber == baseRevision_.number &&
        preDiffCache_->targetRevisionNumber == lastRevision_->number) {
      mutations = std::move(preDiffCache_->mutations);
      preDiffCache_.reset();
    } else {
      preDiffCache_.reset();
      mutations = calculateShadowViewMutations(
          *baseRevision_.rootShadowNode, *lastRevision_->rootShadowNode);
    }

    telemetry.didDiff();

    transaction = MountingTransaction{
        surfaceId_, number_, std::move(mutations), telemetry};
  }

  // Override case
#ifdef RN_SHADOW_TREE_INTROSPECTION
  bool didOverridePullTransaction = false;
#endif
  for (const auto& delegate : mountingOverrideDelegates_) {
    auto mountingOverrideDelegate = delegate.lock();
    auto shouldOverridePullTransaction = mountingOverrideDelegate &&
        mountingOverrideDelegate->shouldOverridePullTransaction();

    if (shouldOverridePullTransaction) {
      TraceSection section2("MountingCoordinator::overridePullTransaction");

      auto mutations = ShadowViewMutation::List{};
      auto telemetry = TransactionTelemetry{};

      if (transaction.has_value()) {
        mutations = transaction->getMutations();
        telemetry = transaction->getTelemetry();
      } else {
        number_++;
        telemetry.willLayout();
        telemetry.didLayout();
        telemetry.willCommit();
        telemetry.didCommit();
        telemetry.willDiff();
        telemetry.didDiff();
      }

      transaction = mountingOverrideDelegate->pullTransaction(
          surfaceId_, number_, telemetry, std::move(mutations));
#ifdef RN_SHADOW_TREE_INTROSPECTION
      didOverridePullTransaction = true;
#endif
    }
  }

#ifdef RN_SHADOW_TREE_INTROSPECTION
  if (transaction.has_value()) {
    TraceSection section2("MountingCoordinator::verifyMutationsForDebugging");

    // We have something to validate.
    auto mutations = transaction->getMutations();

    // No matter what the source of the transaction is, it must be able to
    // mutate the existing stub view tree.
    stubViewTree_.mutate(mutations);

    // If the transaction was overridden, we don't have a model of the shadow
    // tree therefore we cannot validate the validity of the mutation
    // instructions.
    if (!didOverridePullTransaction && lastRevision_.has_value()) {
      auto stubViewTree = buildStubViewTreeWithoutUsingDifferentiator(
          *lastRevision_->rootShadowNode);

      bool treesEqual = stubViewTree_ == stubViewTree;

      if (!treesEqual) {
        // Display debug info
        auto line = std::string{};
        std::stringstream ssOldTree(
            baseRevision_.rootShadowNode->getDebugDescription());
        while (std::getline(ssOldTree, line, '\n')) {
          LOG(ERROR) << "Old tree:" << line;
        }

        std::stringstream ssMutations(getDebugDescription(mutations, {}));
        while (std::getline(ssMutations, line, '\n')) {
          LOG(ERROR) << "Mutations:" << line;
        }

        std::stringstream ssNewTree(
            lastRevision_->rootShadowNode->getDebugDescription());
        while (std::getline(ssNewTree, line, '\n')) {
          LOG(ERROR) << "New tree:" << line;
        }
      }

      react_native_assert(
          (treesEqual) && "Incorrect set of mutations detected.");
    }
  }
#endif

  if (lastRevision_.has_value()) {
    if (baseRevision_.rootShadowNode) {
      deferredDestroy.revision = std::move(baseRevision_);
    }
    baseRevision_ = std::move(*lastRevision_);
    lastRevision_.reset();

    hasPendingTransactionsOverride_ = willPerformAsynchronously;
  }
  return transaction;
}

bool MountingCoordinator::hasPendingTransactions() const {
  std::scoped_lock lock(mutex_);
  return lastRevision_.has_value() || hasPendingTransactionsOverride_;
}

void MountingCoordinator::didPerformAsyncTransactions() const {
  std::scoped_lock lock(mutex_);
  hasPendingTransactionsOverride_ = false;
}

const TelemetryController& MountingCoordinator::getTelemetryController() const {
  return telemetryController_;
}

ShadowTreeRevision MountingCoordinator::getBaseRevision() const {
  std::scoped_lock lock(mutex_);
  return baseRevision_;
}

void MountingCoordinator::setMountingOverrideDelegate(
    std::weak_ptr<const MountingOverrideDelegate> delegate) const {
  std::scoped_lock lock(mutex_);
  mountingOverrideDelegates_.insert(
      mountingOverrideDelegates_.end(), std::move(delegate));
}

void SpeculativePreDiff::setScrollingActiveDelta(int delta) noexcept {
  int prev = gActiveScrollingCount.fetch_add(delta, std::memory_order_acq_rel);
  if (prev + delta < 0) {
    gActiveScrollingCount.store(0, std::memory_order_release);
  }
  if (delta > 0) {
    gLastScrollActivityNs.store(monotonicNowNs(), std::memory_order_release);
  }
}

void SpeculativePreDiff::noteScrollActivity() noexcept {
  gLastScrollActivityNs.store(monotonicNowNs(), std::memory_order_release);
}

bool SpeculativePreDiff::isActivelyScrolling() noexcept {
  if (gActiveScrollingCount.load(std::memory_order_acquire) > 0) {
    return true;
  }
  const uint64_t lastNs = gLastScrollActivityNs.load(std::memory_order_acquire);
  if (lastNs == 0) {
    return false;
  }
  const uint64_t nowNs = monotonicNowNs();
  return nowNs >= lastNs && (nowNs - lastNs) < kScrollActivityWindowNs;
}

bool SpeculativePreDiff::tryClaimPreDiff(
    const MountingCoordinator& coordinator) noexcept {
  if (coordinator.revoked_.load(std::memory_order_acquire)) {
    return false;
  }
  return !coordinator.preDiffScheduled_.exchange(
      true, std::memory_order_seq_cst);
}

void SpeculativePreDiff::beginWakePreDiff(
    const MountingCoordinator& coordinator) noexcept {
  coordinator.inFlightWakePreDiffs_.fetch_add(1, std::memory_order_acq_rel);
}

void SpeculativePreDiff::finishWakePreDiff(
    const MountingCoordinator& coordinator) noexcept {
  coordinator.inFlightWakePreDiffs_.fetch_sub(1, std::memory_order_acq_rel);
}

bool SpeculativePreDiff::hasInFlightWakePreDiff(
    const MountingCoordinator& coordinator) noexcept {
  return coordinator.inFlightWakePreDiffs_.load(std::memory_order_acquire) > 0;
}

bool SpeculativePreDiff::needsPreDiff(
    const MountingCoordinator& coordinator) noexcept {
  if (coordinator.revoked_.load(std::memory_order_acquire)) {
    return false;
  }
  std::scoped_lock lock(coordinator.mutex_);
  if (!coordinator.lastRevision_.has_value() ||
      !coordinator.baseRevision_.rootShadowNode) {
    return false;
  }
  if (coordinator.preDiffCache_.has_value() &&
      coordinator.preDiffCache_->baseRevisionNumber ==
          coordinator.baseRevision_.number &&
      coordinator.preDiffCache_->targetRevisionNumber ==
          coordinator.lastRevision_->number) {
    return false;
  }
  return true;
}

bool SpeculativePreDiff::preDiffLatestRevision(
    const MountingCoordinator& coordinator,
    bool canSkipEmptyWake) {
  auto& scheduledFlag = coordinator.preDiffScheduled_;
  std::shared_lock<std::shared_mutex> revokeLock(
      coordinator.revokeMutex_, std::try_to_lock);
  if (!revokeLock.owns_lock() ||
      coordinator.revoked_.load(std::memory_order_acquire)) {
    scheduledFlag.store(false, std::memory_order_seq_cst);
    return false;
  }

  TraceSection section("SpeculativePreDiff::preDiffLatestRevision");

  std::shared_ptr<const RootShadowNode> snapBase;
  std::shared_ptr<const RootShadowNode> snapTarget;
  ShadowTreeRevision::Number baseNum = -1;
  ShadowTreeRevision::Number targetNum = -1;
  {
    std::scoped_lock lock(coordinator.mutex_);
    // Clear scheduled flag inside mutex_ BEFORE reading lastRevision_ so any
    // subsequent push() + tryClaimPreDiff() is strictly ordered after this
    // snapshot.
    scheduledFlag.store(false, std::memory_order_seq_cst);
    if (!coordinator.lastRevision_.has_value() ||
        !coordinator.baseRevision_.rootShadowNode) {
      return false;
    }
    baseNum = coordinator.baseRevision_.number;
    targetNum = coordinator.lastRevision_->number;
    if (coordinator.preDiffCache_.has_value() &&
        coordinator.preDiffCache_->baseRevisionNumber == baseNum &&
        coordinator.preDiffCache_->targetRevisionNumber == targetNum) {
      return true;
    }
    for (const auto& delegate : coordinator.mountingOverrideDelegates_) {
      auto d = delegate.lock();
      if (d && d->shouldOverridePullTransaction()) {
        return true;
      }
    }
    snapBase = coordinator.baseRevision_.rootShadowNode;
    snapTarget = coordinator.lastRevision_->rootShadowNode;
  }

  if (!snapBase || !snapTarget) {
    return true;
  }

  auto mutations = calculateShadowViewMutations(*snapBase, *snapTarget);

  DeferredRevisionCleanup deferredDestroy;
  {
    std::scoped_lock lock(coordinator.mutex_);
    if (coordinator.revoked_.load(std::memory_order_acquire)) {
      return false;
    }
    if (coordinator.lastRevision_.has_value() &&
        coordinator.baseRevision_.number == baseNum &&
        coordinator.lastRevision_->number == targetNum) {
#ifndef RN_SHADOW_TREE_INTROSPECTION
      if (canSkipEmptyWake && mutations.empty()) {
        bool hasOverride = false;
        for (const auto& delegate : coordinator.mountingOverrideDelegates_) {
          auto d = delegate.lock();
          if (d && d->shouldOverridePullTransaction()) {
            hasOverride = true;
            break;
          }
        }
        if (!hasOverride) {
          coordinator.number_++;
          if (coordinator.baseRevision_.rootShadowNode) {
            deferredDestroy.revision = std::move(coordinator.baseRevision_);
          }
          coordinator.baseRevision_ = std::move(*coordinator.lastRevision_);
          coordinator.lastRevision_.reset();
          coordinator.preDiffCache_.reset();
          return false;
        }
      }
#endif
      coordinator.preDiffCache_ = MountingCoordinator::PreDiffCache{
          baseNum, targetNum, std::move(mutations)};
    }
  }
  return true;
}

} // namespace facebook::react
