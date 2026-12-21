// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bridge between BabylonUnlockMechanism.mm (AuthorizationPlugin) and SwiftUI Liquid Glass views.

#pragma once

#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

typedef void (^BabylonUnlockVerifyCallback)(BOOL ok,
                                            NSString * _Nullable errorCode,
                                            uint32_t failCount,
                                            uint32_t cooldownRemaining,
                                            uint32_t triesUntilNextLock,
                                            BOOL forceNativePassword);

typedef void (^BabylonUnlockStatusCallback)(NSString *jsonStatus);

typedef void (^BabylonUnlockFpStateCallback)(NSString *state,
                                             NSString * _Nullable message,
                                             uint32_t remainingAttempts);

// Create the fullscreen Liquid Glass unlock root view for SecurityAgentHelper-arm64.
NSView *BabylonCreateUnlockRootView(
    NSString *initialStatusJson,
    void (^onVerifyPin)(NSString *pin, BabylonUnlockVerifyCallback done),
    void (^onVerifyPattern)(NSString *pattern, BabylonUnlockVerifyCallback done),
    void (^onVerifyNative)(NSString *username, NSString *password, BabylonUnlockVerifyCallback done),
    void (^onUpdatePrefs)(NSString *defaultMode, NSString *handedness, BOOL hidePattern),
    void (^onFetchStatus)(BabylonUnlockStatusCallback done),
    void (^onSetFpListening)(BOOL active),
    void (^onRegisterFpObserver)(BabylonUnlockFpStateCallback observer)
);

typedef void (^BabylonAdminVerifyCallback)(BOOL ok, NSString * _Nullable errorMessage);

// Create the centered Liquid Glass floating admin authorization view (BabylonUnlockPlugin:admin-auth / session-owner-auth).
NSView *BabylonCreateAdminAuthRootView(
    NSString *title,
    NSString *subtitle,
    NSString *defaultUsername,
    BOOL isSessionOwner,
    BOOL pinEnabled,
    uint32_t pinLength,
    BOOL fpInitiallyAvailable,
    void (^onVerifyPassword)(NSString *username, NSString *password, BabylonAdminVerifyCallback done),
    void (^onVerifyPin)(NSString *pin, BabylonAdminVerifyCallback done),
    void (^onCancel)(void),
    void (^onRegisterFpObserver)(BabylonUnlockFpStateCallback observer)
);

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
