/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#import <React/RCTUtils.h>

NS_ASSUME_NONNULL_BEGIN

RCT_EXTERN NSDictionary<NSString *, id> *RCTJSErrorFromCodeMessageAndNSErrorIgnoreCallStack(
    NSString *__nullable code,
    NSString *__nullable message,
    NSError *__nullable error,
    BOOL ignoreCallStack);

NS_ASSUME_NONNULL_END
