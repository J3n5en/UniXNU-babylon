/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * BabylonCamera.app — Container host application for Xiaomi MIX Fold 3
 * CMIOExtension (com.babylon.Camera.Extension.systemextension).
 *
 * CLI usage:
 *   /Applications/BabylonCamera.app/Contents/MacOS/BabylonCamera activate [SECONDS]
 *   /Applications/BabylonCamera.app/Contents/MacOS/BabylonCamera deactivate [SECONDS]
 *   /Applications/BabylonCamera.app/Contents/MacOS/BabylonCamera properties
 *   /Applications/BabylonCamera.app/Contents/MacOS/BabylonCamera window
 *
 * Exit codes: 0=completed/ok, 1=failed, 2=usage, 3=awaiting user approval, 4=needs reboot.
 */
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <SystemExtensions/SystemExtensions.h>

#include "BabylonCameraDevices.h"

static NSString *const kBabylonCamExtID = @BABYLON_CAM_EXT_BUNDLE_ID;

@interface BabylonCamSysExtDelegate : NSObject <OSSystemExtensionRequestDelegate>
@property(atomic) int status;
@property(atomic) BOOL done;
@end

@implementation BabylonCamSysExtDelegate
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext {
    printf("BabylonCamera: replacing %s (%s) with %s (%s)\n",
           existing.bundleShortVersion.UTF8String ?: "?",
           existing.bundleVersion.UTF8String ?: "?",
           ext.bundleShortVersion.UTF8String ?: "?",
           ext.bundleVersion.UTF8String ?: "?");
    return OSSystemExtensionReplacementActionReplace;
}

- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request {
    printf("BabylonCamera: awaiting user approval in System Settings > General > Login Items & Extensions > Camera Extensions\n");
    fflush(stdout);
    self.status = 3;
}

- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result {
    printf("BabylonCamera: request finished: %s\n",
           result == OSSystemExtensionRequestCompleted ? "completed"
           : result == OSSystemExtensionRequestWillCompleteAfterReboot ? "will complete after reboot"
           : "unknown");
    self.status = (result == OSSystemExtensionRequestCompleted) ? 0 : 4;
    self.done = YES;
}

- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error {
    printf("BabylonCamera: request failed: %s (%ld) %s\n",
           error.domain.UTF8String ?: "unknown", (long)error.code,
           error.localizedDescription.UTF8String ?: "");
    self.status = 1;
    self.done = YES;
}

- (void)request:(OSSystemExtensionRequest *)request
foundProperties:(NSArray<OSSystemExtensionProperties *> *)properties {
    if (!properties.count) {
        printf("BabylonCamera: sysextd has no registered %s\n", kBabylonCamExtID.UTF8String);
    }
    for (OSSystemExtensionProperties *p in properties) {
        printf("BabylonCamera: %s %s (%s): enabled=%d awaitingApproval=%d uninstalling=%d\n",
               p.bundleIdentifier.UTF8String ?: "?",
               p.bundleShortVersion.UTF8String ?: "?",
               p.bundleVersion.UTF8String ?: "?",
               p.isEnabled ? 1 : 0,
               p.isAwaitingUserApproval ? 1 : 0,
               p.isUninstalling ? 1 : 0);
    }
    self.status = 0;
    self.done = YES;
}
@end

@interface BabylonCamStatusPanel : NSObject <NSApplicationDelegate, OSSystemExtensionRequestDelegate>
@property(strong) NSWindow *window;
@property(strong) NSTextField *stateField;
@property(strong) NSButton *activateButton;
@property(strong) OSSystemExtensionRequest *activeRequest;
@end

@implementation BabylonCamStatusPanel
- (void)showState:(NSString *)text {
    self.stateField.stringValue = text;
    printf("BabylonCamera: %s\n", text.UTF8String);
}

- (void)submitRequest:(OSSystemExtensionRequest *)request {
    self.activeRequest = request;
    request.delegate = self;
    [OSSystemExtensionManager.sharedManager submitRequest:request];
}

- (void)refreshState {
    [self submitRequest:[OSSystemExtensionRequest propertiesRequestForExtension:kBabylonCamExtID
                                                                          queue:dispatch_get_main_queue()]];
}

- (void)onActivate:(id)sender {
    self.activateButton.enabled = NO;
    self.stateField.stringValue = @"正在激活 Xiaomi MIX Fold 3 Camera 扩展…";
    [self submitRequest:[OSSystemExtensionRequest activationRequestForExtension:kBabylonCamExtID
                                                                          queue:dispatch_get_main_queue()]];
}

- (void)onOpenSettings:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"]];
}

- (void)onOpenPhotoBooth:(id)sender {
    [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:@"/System/Applications/Photo Booth.app"]
                                        configuration:[NSWorkspaceOpenConfiguration configuration]
                                    completionHandler:nil];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    NSTextField *title = [NSTextField labelWithString:@"Xiaomi MIX Fold 3 Camera"];
    title.font = [NSFont boldSystemFontOfSize:19];
    NSTextField *subtitle = [NSTextField wrappingLabelWithString:
        @"通过 CoreMediaIO 系统扩展向 Photo Booth、FaceTime、QuickTime 与微信提供前后摄像头。"];
    self.stateField = [NSTextField wrappingLabelWithString:@"正在读取扩展状态…"];

    self.activateButton = [NSButton buttonWithTitle:@"激活相机扩展" target:self action:@selector(onActivate:)];
    self.activateButton.bezelStyle = NSBezelStyleRounded;
    NSButton *settingsBtn = [NSButton buttonWithTitle:@"相机扩展设置…" target:self action:@selector(onOpenSettings:)];
    settingsBtn.bezelStyle = NSBezelStyleRounded;
    NSButton *boothBtn = [NSButton buttonWithTitle:@"打开 Photo Booth" target:self action:@selector(onOpenPhotoBooth:)];
    boothBtn.bezelStyle = NSBezelStyleRounded;

    NSStackView *row = [NSStackView stackViewWithViews:@[self.activateButton, settingsBtn, boothBtn]];
    NSStackView *col = [NSStackView stackViewWithViews:@[title, subtitle, self.stateField, row]];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.alignment = NSLayoutAttributeLeading;
    col.spacing = 12;
    col.edgeInsets = NSEdgeInsetsMake(20, 20, 20, 20);

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 520, 210)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"Xiaomi MIX Fold 3 Camera";
    self.window.releasedWhenClosed = NO;
    self.window.contentView = col;
    [self.window setContentSize:NSMakeSize(520, 210)];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activate];
    [self refreshState];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    return YES;
}

- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext {
    return OSSystemExtensionReplacementActionReplace;
}

- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request {
    self.activateButton.enabled = YES;
    [self showState:@"请在「系统设置 › 通用 › 登录项与扩展 › 相机扩展」中允许 Xiaomi MIX Fold 3 Camera。"];
}

- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result {
    self.activateButton.enabled = YES;
    if (result == OSSystemExtensionRequestCompleted) {
        [self refreshState];
    } else {
        [self showState:@"扩展将在重启后生效。"];
    }
}

- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error {
    self.activateButton.enabled = YES;
    [self showState:[NSString stringWithFormat:@"激活失败：%@ (%ld) %@",
                     error.domain, (long)error.code, error.localizedDescription]];
}

- (void)request:(OSSystemExtensionRequest *)request
foundProperties:(NSArray<OSSystemExtensionProperties *> *)properties {
    if (!properties.count) {
        [self showState:@"相机扩展尚未安装，点击「激活相机扩展」进行注册。"];
        return;
    }
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (OSSystemExtensionProperties *p in properties) {
        NSString *st = p.isUninstalling ? @"正在卸载"
                     : p.isAwaitingUserApproval ? @"等待系统设置批准"
                     : p.isEnabled ? @"已激活" : @"未启用";
        [lines addObject:[NSString stringWithFormat:@"扩展 %@ (%@): %@",
                          p.bundleShortVersion, p.bundleVersion, st]];
    }
    [self showState:[lines componentsJoinedByString:@"\n"]];
}
@end

static BOOL launchedAsGuiApp(int argc) {
    const char *launched = getenv("__CFBundleIdentifier");
    NSString *own = NSBundle.mainBundle.bundleIdentifier;
    return argc == 1 && launched && own && strcmp(launched, own.UTF8String) == 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (launchedAsGuiApp(argc) || (argc > 1 && strcmp(argv[1], "window") == 0)) {
            NSApplication *app = NSApplication.sharedApplication;
            static BabylonCamStatusPanel *panel = nil;
            panel = [[BabylonCamStatusPanel alloc] init];
            app.delegate = panel;
            [app setActivationPolicy:NSApplicationActivationPolicyRegular];
            [app run];
            return 0;
        }
        const char *cmd = (argc > 1) ? argv[1] : "properties";
        const double waitSec = (argc > 2) ? atof(argv[2]) : 60.0;
        dispatch_queue_t q = dispatch_get_main_queue();
        OSSystemExtensionRequest *req = nil;
        if (strcmp(cmd, "activate") == 0) {
            req = [OSSystemExtensionRequest activationRequestForExtension:kBabylonCamExtID queue:q];
        } else if (strcmp(cmd, "deactivate") == 0) {
            req = [OSSystemExtensionRequest deactivationRequestForExtension:kBabylonCamExtID queue:q];
        } else if (strcmp(cmd, "properties") == 0) {
            req = [OSSystemExtensionRequest propertiesRequestForExtension:kBabylonCamExtID queue:q];
        } else {
            fprintf(stderr, "usage: BabylonCamera activate|deactivate [SECONDS] | properties | window\n");
            return 2;
        }
        printf("BabylonCamera: %s %s (bundle=%s uid=%u)\n",
               cmd, kBabylonCamExtID.UTF8String,
               NSBundle.mainBundle.bundlePath.UTF8String ?: "?", (unsigned)getuid());
        BabylonCamSysExtDelegate *del = [[BabylonCamSysExtDelegate alloc] init];
        del.status = 1;
        req.delegate = del;
        [OSSystemExtensionManager.sharedManager submitRequest:req];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:(waitSec > 0.0 ? waitSec : 60.0)];
        while (!del.done && [deadline timeIntervalSinceNow] > 0.0) {
            [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                                  beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.2]];
        }
        if (!del.done) {
            printf("BabylonCamera: timed out after %.0fs%s\n",
                   waitSec, del.status == 3 ? " (awaiting user approval)" : "");
        }
        return del.status;
    }
}
