#import <AppKit/AppKit.h>
#include <dispatch/dispatch.h>
#include <string.h>
#include "workspace.h"

@interface WorkspaceObserver : NSObject {
    WorkspaceCallbacks _callbacks;
    void *_ctx;
}
- (instancetype)initWithCallbacks:(const WorkspaceCallbacks *)callbacks
                              ctx:(void *)ctx;
- (void)start;
- (void)stop;
- (void)dispatchOnMain:(void (^)(void))block;
@end

static WorkspaceObserver *g_observer = nil;

@implementation WorkspaceObserver

- (instancetype)initWithCallbacks:(const WorkspaceCallbacks *)callbacks
                              ctx:(void *)ctx
{
    self = [super init];
    if (self != nil) {
        if (callbacks != NULL) {
            _callbacks = *callbacks;
        } else {
            memset(&_callbacks, 0, sizeof(_callbacks));
        }
        _ctx = ctx;
    }
    return self;
}

- (void)dispatchOnMain:(void (^)(void))block
{
    WorkspaceObserver *observer = self;
    if ([NSThread isMainThread]) {
        if (g_observer == observer) {
            block();
        }
        return;
    }
    __weak WorkspaceObserver *weakSelf = observer;
    dispatch_async(dispatch_get_main_queue(), ^{
        WorkspaceObserver *strongSelf = weakSelf;
        if (strongSelf == nil || g_observer != strongSelf) {
            return;
        }
        block();
    });
}

- (void)start
{
    NSNotificationCenter *wsCenter =
        [[NSWorkspace sharedWorkspace] notificationCenter];
    [wsCenter addObserver:self
                 selector:@selector(handleDidLaunch:)
                     name:NSWorkspaceDidLaunchApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleDidActivate:)
                     name:NSWorkspaceDidActivateApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleDidHide:)
                     name:NSWorkspaceDidHideApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleDidUnhide:)
                     name:NSWorkspaceDidUnhideApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleDidTerminate:)
                     name:NSWorkspaceDidTerminateApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleWillSleep:)
                     name:NSWorkspaceWillSleepNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleScreensDidSleep:)
                     name:NSWorkspaceScreensDidSleepNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleDidWake:)
                     name:NSWorkspaceDidWakeNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(handleScreensDidWake:)
                     name:NSWorkspaceScreensDidWakeNotification
                   object:nil];

    NSDistributedNotificationCenter *distCenter =
        [NSDistributedNotificationCenter defaultCenter];
    [distCenter addObserver:self
                   selector:@selector(handleScreenLocked:)
                       name:@"com.apple.screenIsLocked"
                     object:nil];
    [distCenter addObserver:self
                   selector:@selector(handleScreenUnlocked:)
                       name:@"com.apple.screenIsUnlocked"
                     object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(handleScreenParamsChanged:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];
}

- (void)stop
{
    NSNotificationCenter *wsCenter =
        [[NSWorkspace sharedWorkspace] notificationCenter];
    [wsCenter removeObserver:self];
    NSDistributedNotificationCenter *distCenter =
        [NSDistributedNotificationCenter defaultCenter];
    [distCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)handleDidLaunch:(NSNotification *)note
{
    NSRunningApplication *app =
        note.userInfo[NSWorkspaceApplicationKey];
    if (![app isKindOfClass:[NSRunningApplication class]]) {
        return;
    }
    pid_t pid = app.processIdentifier;
    if (pid <= 0) {
        return;
    }
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_app_launch != NULL) {
            self->_callbacks.on_app_launch(pid, self->_ctx);
        }
    }];
}

- (void)handleDidActivate:(NSNotification *)note
{
    NSRunningApplication *app =
        note.userInfo[NSWorkspaceApplicationKey];
    if (![app isKindOfClass:[NSRunningApplication class]]) {
        return;
    }
    pid_t pid = app.processIdentifier;
    if (pid <= 0) {
        return;
    }
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_app_activate != NULL) {
            self->_callbacks.on_app_activate(pid, self->_ctx);
        }
    }];
}

- (void)handleDidHide:(NSNotification *)note
{
    NSRunningApplication *app =
        note.userInfo[NSWorkspaceApplicationKey];
    if (![app isKindOfClass:[NSRunningApplication class]]) {
        return;
    }
    pid_t pid = app.processIdentifier;
    if (pid <= 0) {
        return;
    }
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_app_hide != NULL) {
            self->_callbacks.on_app_hide(pid, self->_ctx);
        }
    }];
}

- (void)handleDidUnhide:(NSNotification *)note
{
    NSRunningApplication *app =
        note.userInfo[NSWorkspaceApplicationKey];
    if (![app isKindOfClass:[NSRunningApplication class]]) {
        return;
    }
    pid_t pid = app.processIdentifier;
    if (pid <= 0) {
        return;
    }
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_app_unhide != NULL) {
            self->_callbacks.on_app_unhide(pid, self->_ctx);
        }
    }];
}

- (void)handleDidTerminate:(NSNotification *)note
{
    NSRunningApplication *app =
        note.userInfo[NSWorkspaceApplicationKey];
    if (![app isKindOfClass:[NSRunningApplication class]]) {
        return;
    }
    pid_t pid = app.processIdentifier;
    if (pid <= 0) {
        return;
    }
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_app_terminate != NULL) {
            self->_callbacks.on_app_terminate(pid, self->_ctx);
        }
    }];
}

- (void)handleWillSleep:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_sleep != NULL) {
            self->_callbacks.on_sleep(self->_ctx);
        }
    }];
}

- (void)handleScreensDidSleep:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_sleep != NULL) {
            self->_callbacks.on_sleep(self->_ctx);
        }
    }];
}

- (void)handleDidWake:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_wake != NULL) {
            self->_callbacks.on_wake(self->_ctx);
        }
    }];
}

- (void)handleScreensDidWake:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_wake != NULL) {
            self->_callbacks.on_wake(self->_ctx);
        }
    }];
}

- (void)handleScreenLocked:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_screen_lock != NULL) {
            self->_callbacks.on_screen_lock(self->_ctx);
        }
    }];
}

- (void)handleScreenUnlocked:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_screen_unlock != NULL) {
            self->_callbacks.on_screen_unlock(self->_ctx);
        }
    }];
}

- (void)handleScreenParamsChanged:(NSNotification *)note
{
    (void)note;
    [self dispatchOnMain:^{
        if (g_observer != self) {
            return;
        }
        if (self->_callbacks.on_screen_params_change != NULL) {
            self->_callbacks.on_screen_params_change(self->_ctx);
        }
    }];
}

@end

static void ensure_app_prohibited(void)
{
    if (NSApp == nil) {
        [NSApplication sharedApplication];
    }
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
}

bool workspace_get_main_screen_insets(double *out_top, double *out_left,
                                      double *out_bottom, double *out_right)
{
    if (out_top != NULL) *out_top = 0.0;
    if (out_left != NULL) *out_left = 0.0;
    if (out_bottom != NULL) *out_bottom = 0.0;
    if (out_right != NULL) *out_right = 0.0;

    @autoreleasepool {
        ensure_app_prohibited();
        NSArray<NSScreen *> *screens = [NSScreen screens];
        if (screens == nil || screens.count == 0) {
            return false;
        }
        CGDirectDisplayID main_id = CGMainDisplayID();
        NSScreen *main_screen = nil;
        for (NSScreen *screen in screens) {
            NSNumber *num = screen.deviceDescription[@"NSScreenNumber"];
            if (num != nil &&
                (CGDirectDisplayID)[num unsignedIntValue] == main_id) {
                main_screen = screen;
                break;
            }
        }
        if (main_screen == nil) {
            main_screen = screens[0];
        }
        NSRect frame = main_screen.frame;
        NSRect visible = main_screen.visibleFrame;
        double top = (frame.origin.y + frame.size.height) -
                     (visible.origin.y + visible.size.height);
        double left = visible.origin.x - frame.origin.x;
        double bottom = visible.origin.y - frame.origin.y;
        double right = (frame.origin.x + frame.size.width) -
                       (visible.origin.x + visible.size.width);
        if (top < 0.0) top = 0.0;
        if (left < 0.0) left = 0.0;
        if (bottom < 0.0) bottom = 0.0;
        if (right < 0.0) right = 0.0;
        if (out_top != NULL) *out_top = top;
        if (out_left != NULL) *out_left = left;
        if (out_bottom != NULL) *out_bottom = bottom;
        if (out_right != NULL) *out_right = right;
        return true;
    }
}

bool workspace_activate_pid(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    @autoreleasepool {
        NSRunningApplication *app =
            [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (app == nil || app.terminated) {
            return false;
        }
        if (app.active) {
            return true;
        }
        return [app activateWithOptions:0];
    }
}

void workspace_observer_start(const WorkspaceCallbacks *callbacks, void *ctx)
{
    ensure_app_prohibited();
    if (g_observer != nil) {
        [g_observer stop];
        g_observer = nil;
    }
    WorkspaceObserver *observer =
        [[WorkspaceObserver alloc] initWithCallbacks:callbacks ctx:ctx];
    if (observer == nil) {
        return;
    }
    g_observer = observer;
    [observer start];
}

void workspace_observer_stop(void)
{
    if (g_observer != nil) {
        [g_observer stop];
        g_observer = nil;
    }
}
