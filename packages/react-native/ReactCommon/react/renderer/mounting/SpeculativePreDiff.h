/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <react/cxxstableapi/PrivateGuard.h>

#include <cstdint>

namespace facebook::react {

class MountingCoordinator;
class UIManager;

/*
 * Runtime-adaptive 2<->3 thread Speculative Lock-Free Background Pre-Diff and
 * lock-free mount-observer fast-paths.
 *
 * - First-screen (C) & stationary interactions (R): stay on the direct 2-thread
 *   path (0 extra thread hop).
 * - Active scrolling (F): snapshot immutable RootShadowNode pointers under a
 *   ~10ns lock and run `calculateShadowViewMutations` lock-free on a dedicated
 *   worker queue before handing off to the UI Main Thread.
 */
struct SpeculativePreDiff {
  static void setScrollingActiveDelta(int delta) noexcept;
  static void noteScrollActivity() noexcept;
  static bool isActivelyScrolling() noexcept;

  static bool tryClaimPreDiff(const MountingCoordinator &coordinator) noexcept;
  static void beginWakePreDiff(const MountingCoordinator &coordinator) noexcept;
  static void finishWakePreDiff(const MountingCoordinator &coordinator) noexcept;
  static bool hasInFlightWakePreDiff(const MountingCoordinator &coordinator) noexcept;
  static bool needsPreDiff(const MountingCoordinator &coordinator) noexcept;

  /*
   * Runs `calculateShadowViewMutations` lock-free for the latest pushed
   * revision and caches the resulting mutation list on `coordinator`.
   * Returns `false` only when `canSkipEmptyWake` is true and an empty mutation
   * diff was safely fast-consumed without needing to wake the UI Main Thread.
   */
  static bool preDiffLatestRevision(
      const MountingCoordinator &coordinator,
      bool canSkipEmptyWake = false);

  /*
   * Lock-free O(1) queries for post-mount `UIManager::reportMount` and active
   * mount observers (e.g. `IntersectionObserverManager` or platform observers).
   */
  static bool needsReportMount(const UIManager &uiManager) noexcept;
  static bool hasAnyActiveMountObservers() noexcept;
  static void setPlatformMountObserverDelta(int delta) noexcept;
  static bool hasPlatformMountObservers() noexcept;
};

} // namespace facebook::react
