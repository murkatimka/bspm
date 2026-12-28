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
}

- (void)stop
{
    NSNotificationCenter *wsCenter =
        [[NSWorkspace sharedWorkspace] notificationCenter];
    [wsCenter removeObserver:self];
    NSDistributedNotificationCenter *distCenter =
        [NSDistributedNotificationCenter defaultCenter];
    [distCenter removeObserver:self];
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

@end

void workspace_observer_start(const WorkspaceCallbacks *callbacks, void *ctx)
{
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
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
