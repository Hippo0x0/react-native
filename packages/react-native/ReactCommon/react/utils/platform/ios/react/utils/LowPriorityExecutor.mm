/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#import "LowPriorityExecutor.h"

#import <Foundation/Foundation.h>

namespace facebook::react::LowPriorityExecutor {

void execute(std::function<void()> &&workItem)
{
  static dispatch_queue_t reaperQueue = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    reaperQueue = dispatch_queue_create("com.facebook.react.fabric.lowPriorityReaper", attr);
  });
  std::function<void()> localWorkItem = std::move(workItem);
  dispatch_async(reaperQueue, ^{
    localWorkItem();
  });
}

} // namespace facebook::react::LowPriorityExecutor
