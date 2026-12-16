/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "StateWrapperImpl.h"
#include <fbjni/fbjni.h>
#include <pthread.h>
#include <react/featureflags/ReactNativeFeatureFlags.h>
#include <react/jni/ReadableNativeMap.h>
#include <react/renderer/core/EventQueue.h>
#include <react/renderer/mapbuffer/MapBuffer.h>
#include <react/renderer/mapbuffer/MapBufferBuilder.h>
#include <react/renderer/mounting/SpeculativePreDiff.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace facebook::jni;

namespace facebook::react {

namespace {

class OrdinaryScrollStateCoalescer {
 public:
  static OrdinaryScrollStateCoalescer& instance() {
    static auto* coalescer = new OrdinaryScrollStateCoalescer();
    return *coalescer;
  }

  void cancel(const void* key) {
    std::lock_guard<std::mutex> dispatchLock(dispatchMutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.erase(key);
    generations_.erase(key);
  }

  void defer(
      const void* key,
      const std::shared_ptr<const State>& state,
      folly::dynamic&& data,
      EventQueue::UpdateMode updateMode,
      std::chrono::milliseconds delay = std::chrono::milliseconds(150)) {
    const auto deadline = std::chrono::steady_clock::now() + delay;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const uint64_t gen = ++generations_[key];
      auto& entry = pending_[key];
      entry.state = state;
      entry.data = std::move(data);
      entry.updateMode = updateMode;
      entry.generation = gen;
      entry.flushAt = deadline;
    }
    cv_.notify_one();
  }

  void dispatchImmediate(
      const void* key,
      const std::shared_ptr<const State>& state,
      folly::dynamic&& data,
      EventQueue::UpdateMode updateMode) {
    std::lock_guard<std::mutex> dispatchLock(dispatchMutex_);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_.erase(key);
      generations_.erase(key);
    }
    state->updateState(std::move(data), updateMode);
  }

 private:
  struct PendingEntry {
    std::weak_ptr<const State> state;
    folly::dynamic data{nullptr};
    EventQueue::UpdateMode updateMode{EventQueue::UpdateMode::Asynchronous};
    uint64_t generation{0};
    std::chrono::steady_clock::time_point flushAt{};
  };

  struct ReadyEntry {
    const void* key{nullptr};
    std::shared_ptr<const State> state;
    folly::dynamic data;
    EventQueue::UpdateMode updateMode;
    uint64_t generation{0};
  };

  OrdinaryScrollStateCoalescer() {
    worker_ = std::thread([this]() {
      pthread_setname_np(pthread_self(), "rn-scroll-sync");
      jni::ThreadScope::WithClassLoader([this]() { run(); });
    });
    worker_.detach();
  }

  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      if (pending_.empty()) {
        cv_.wait(lock, [this]() { return !pending_.empty(); });
      }
      const auto now = std::chrono::steady_clock::now();
      auto nextWake = std::chrono::steady_clock::time_point::max();
      std::vector<ReadyEntry> ready;
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.flushAt <= now) {
          if (auto locked = it->second.state.lock()) {
            ready.push_back(ReadyEntry{
                it->first,
                std::move(locked),
                std::move(it->second.data),
                it->second.updateMode,
                it->second.generation});
          } else {
            generations_.erase(it->first);
          }
          it = pending_.erase(it);
        } else {
          if (it->second.flushAt < nextWake) {
            nextWake = it->second.flushAt;
          }
          ++it;
        }
      }
      if (!ready.empty()) {
        lock.unlock();
        for (auto& item : ready) {
          // Serialize flush against concurrent immediate dispatch / cancel so
          // a task that was just dequeued can never overwrite a newer immediate
          // update (e.g., scroll-to-top) or a superseded State revision.
          std::lock_guard<std::mutex> dispatchLock(dispatchMutex_);
          bool stillCurrent = false;
          {
            std::lock_guard<std::mutex> genLock(mutex_);
            auto genIt = generations_.find(item.key);
            if (genIt != generations_.end() &&
                genIt->second == item.generation) {
              stillCurrent = true;
              generations_.erase(genIt);
            }
          }
          if (stillCurrent &&
              item.state->getMostRecentStateIfObsolete() == nullptr) {
            item.state->updateState(std::move(item.data), item.updateMode);
          }
        }
        lock.lock();
      } else if (nextWake != std::chrono::steady_clock::time_point::max()) {
        cv_.wait_until(lock, nextWake);
      }
    }
  }

  std::mutex dispatchMutex_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::unordered_map<const void*, PendingEntry> pending_;
  std::unordered_map<const void*, uint64_t> generations_;
  std::thread worker_;
};

} // namespace

StateWrapperImpl::~StateWrapperImpl() {
  OrdinaryScrollStateCoalescer::instance().cancel(this);
}

jni::local_ref<ReadableNativeMap::jhybridobject>
StateWrapperImpl::getStateDataImpl() {
  if (state_) {
    folly::dynamic map = state_->getDynamic();
    return ReadableNativeMap::newObjectCxxArgs(std::move(map));
  } else {
    return nullptr;
  }
}

jni::local_ref<JReadableMapBuffer::jhybridobject>
StateWrapperImpl::getStateMapBufferDataImpl() {
  if (state_) {
    MapBuffer map = state_->getMapBuffer();
    return JReadableMapBuffer::createWithContents(std::move(map));
  } else {
    return nullptr;
  }
}

jni::local_ref<jobject> StateWrapperImpl::getStateDataReferenceImpl() {
  if (state_) {
    return state_->getJNIReference();
  }
  return nullptr;
}

void StateWrapperImpl::updateStateImpl(NativeMap* map, jint updateMode) {
  if (state_) {
    // Get folly::dynamic from map
    auto dynamicMap = map->consume();
    const auto mode = static_cast<EventQueue::UpdateMode>(updateMode);
    if (dynamicMap.isObject() && dynamicMap.count("contentOffsetTop") &&
        dynamicMap.count("contentOffsetLeft")) {
      const auto& topVal = dynamicMap["contentOffsetTop"];
      const auto& leftVal = dynamicMap["contentOffsetLeft"];
      const bool nonZeroOffset =
          (topVal.isNumber() && topVal.asDouble() != 0.0) ||
          (leftVal.isNumber() && leftVal.asDouble() != 0.0);
      if (nonZeroOffset) {
        SpeculativePreDiff::noteScrollActivity();
      }
      if (nonZeroOffset && mode == EventQueue::UpdateMode::Asynchronous &&
          !ReactNativeFeatureFlags::enableViewCulling() &&
          !SpeculativePreDiff::hasAnyActiveMountObservers()) {
        const bool hasScrollAwayTop =
            dynamicMap.count("scrollAwayPaddingTop") &&
            dynamicMap["scrollAwayPaddingTop"].isNumber() &&
            dynamicMap["scrollAwayPaddingTop"].asDouble() != 0.0;
        const bool hasScrollAwayBottom =
            dynamicMap.count("scrollAwayPaddingBottom") &&
            dynamicMap["scrollAwayPaddingBottom"].isNumber() &&
            dynamicMap["scrollAwayPaddingBottom"].asDouble() != 0.0;
        if (!hasScrollAwayTop && !hasScrollAwayBottom) {
          OrdinaryScrollStateCoalescer::instance().defer(
              this, state_, std::move(dynamicMap), mode);
          return;
        }
      }
      // Serialize immediate dispatch against any pending or already-dequeued
      // deferred scroll offset so stale updates can never overwrite a newer
      // immediate offset (e.g., scrolling back to offset 0).
      OrdinaryScrollStateCoalescer::instance().dispatchImmediate(
          this, state_, std::move(dynamicMap), mode);
      return;
    }
    // Set state
    state_->updateState(std::move(dynamicMap), mode);
  }
}

void StateWrapperImpl::setState(std::shared_ptr<const State> state) {
  if (state_.get() != state.get()) {
    OrdinaryScrollStateCoalescer::instance().cancel(this);
  }
  state_ = std::move(state);
}

std::shared_ptr<const State> StateWrapperImpl::getState() const {
  return state_;
}

void StateWrapperImpl::registerNatives() {
  registerHybrid({
      makeNativeMethod("getStateDataImpl", StateWrapperImpl::getStateDataImpl),
      makeNativeMethod("updateStateImpl", StateWrapperImpl::updateStateImpl),
      makeNativeMethod(
          "getStateMapBufferDataImpl",
          StateWrapperImpl::getStateMapBufferDataImpl),
      makeNativeMethod(
          "getStateDataReferenceImpl",
          StateWrapperImpl::getStateDataReferenceImpl),
  });
}

} // namespace facebook::react
