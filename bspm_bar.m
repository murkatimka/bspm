#import <AppKit/AppKit.h>

#include <errno.h>
#include <crt_externs.h>
#include <spawn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RECONNECT_DELAY_SEC 2

static _Atomic int g_active_socket_fd = -1;
static _Atomic bool g_shutting_down = false;

@interface BarController : NSObject {
    NSInteger _counts[9];
    BOOL _layoutMaster;
    BOOL _disconnectedShown;
}

@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) dispatch_source_t sigintSource;
@property (nonatomic, strong) dispatch_source_t sigtermSource;
@property (nonatomic, assign) BOOL isConnected;
@property (nonatomic, assign) int activeDesktop;
@property (nonatomic, copy) NSString *statusTitle;
@property (nonatomic, copy) NSString *warningText;
@property (nonatomic, assign) uint64_t warningToken;
@property (nonatomic, assign) BOOL serviceBusy;

- (void)setup;
- (void)applyStatusLine:(NSString *)line;
- (void)showWarning:(NSString *)message;
- (void)refreshButtonTitle;
- (void)setDisconnected;
- (void)rebuildMenu;
- (void)selectDesktop:(NSMenuItem *)sender;
- (void)toggleLayout:(NSMenuItem *)sender;
- (void)stopDaemon:(NSMenuItem *)sender;
- (void)startDaemon:(NSMenuItem *)sender;
- (void)restartDaemon:(NSMenuItem *)sender;
- (void)quitApp:(NSMenuItem *)sender;
- (void)sendCommand:(NSString *)command;

@end

static void connect_and_read(BarController *controller);
static void schedule_reconnect(BarController *controller);

static bool resolve_socket_path(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    const char *override = getenv("BSPM_SOCKET");
    if (override != NULL && override[0] != '\0') {
        int n = snprintf(out, out_size, "%s", override);
        return n > 0 && (size_t)n < out_size;
    }
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }
    int n = snprintf(out, out_size,
                     "%s/Library/Application Support/bspm/bspm.socket",
                     home);
    return n > 0 && (size_t)n < out_size;
}

static int open_socket_connection(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (!resolve_socket_path(address.sun_path, sizeof(address.sun_path))) {
        close(fd);
        return -1;
    }
    address.sun_len = (uint8_t)SUN_LEN(&address);
    socklen_t address_length = (socklen_t)SUN_LEN(&address);

    if (connect(fd, (struct sockaddr *)&address, address_length) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool write_all(int fd, const char *data, size_t length)
{
    while (length > 0) {
        ssize_t sent = send(fd, data, length, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (sent == 0) {
            return false;
        }
        data += sent;
        length -= (size_t)sent;
    }
    return true;
}

static bool send_command(const char *command)
{
    int fd = open_socket_connection();
    if (fd < 0) {
        return false;
    }
    bool ok = write_all(fd, command, strlen(command));
    close(fd);
    return ok;
}

static bool quit_daemon_and_wait(int timeout_ms)
{
    int fd = open_socket_connection();
    if (fd < 0) {
        return false;
    }

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    pid_t pid = 0;
    socklen_t pid_len = (socklen_t)sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &pid_len) != 0 ||
        pid_len != (socklen_t)sizeof(pid)) {
        pid = 0;
    }

    static const char quit_cmd[] = "quit\n";
    if (!write_all(fd, quit_cmd, sizeof(quit_cmd) - 1)) {
        close(fd);
        return false;
    }

    char reply[64];
    size_t total = 0;
    while (total < sizeof(reply) - 1) {
        ssize_t got = recv(fd, reply + total, sizeof(reply) - 1 - total, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
        if (memchr(reply, '\n', total) != NULL) {
            break;
        }
    }
    reply[total] = '\0';
    close(fd);

    if (total < 2 || strncmp(reply, "ok", 2) != 0) {
        return false;
    }
    if (pid <= 0) {
        return true;
    }

    struct timespec pause_ts = {0, 50000000L};
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 50) {
        if (kill(pid, 0) != 0 && (errno == ESRCH || errno == EPERM)) {
            return true;
        }
        (void)nanosleep(&pause_ts, NULL);
    }
    return false;
}

static bool launchctl_kickstart_bspm(void)
{
    char target[64];
    int written = snprintf(target, sizeof(target),
                           "gui/%u/com.local.bspm", (unsigned)getuid());
    if (written <= 0 || (size_t)written >= sizeof(target)) {
        return false;
    }

    bool ok = false;
    posix_spawnattr_t attr;
    bool attr_init = false;
    posix_spawn_file_actions_t actions;
    bool actions_init = false;

    if (posix_spawnattr_init(&attr) != 0) {
        goto cleanup;
    }
    attr_init = true;

    sigset_t default_sigs;
    (void)sigemptyset(&default_sigs);
    (void)sigaddset(&default_sigs, SIGCHLD);
    (void)sigaddset(&default_sigs, SIGPIPE);
    (void)sigaddset(&default_sigs, SIGINT);
    (void)sigaddset(&default_sigs, SIGTERM);
    if (posix_spawnattr_setsigdefault(&attr, &default_sigs) != 0 ||
        posix_spawnattr_setflags(&attr, (short)(POSIX_SPAWN_SETSIGDEF |
                                                POSIX_SPAWN_CLOEXEC_DEFAULT)) != 0) {
        goto cleanup;
    }

    if (posix_spawn_file_actions_init(&actions) != 0) {
        goto cleanup;
    }
    actions_init = true;

    if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                         O_RDONLY, 0) != 0 ||
        posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO) != 0) {
        goto cleanup;
    }

    pid_t pid = 0;
    char *const args[] = {"/bin/launchctl", "kickstart", target, NULL};
    if (posix_spawn(&pid, "/bin/launchctl", &actions, &attr, args,
                    *_NSGetEnviron()) != 0) {
        goto cleanup;
    }

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        ok = true;
    }

cleanup:
    if (actions_init) {
        (void)posix_spawn_file_actions_destroy(&actions);
    }
    if (attr_init) {
        (void)posix_spawnattr_destroy(&attr);
    }
    return ok;
}

static void shutdown_active_socket(void)
{
    atomic_store(&g_shutting_down, true);
    int fd = atomic_exchange(&g_active_socket_fd, -1);
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
}

@implementation BarController

- (instancetype)init
{
    self = [super init];
    if (self != nil) {
        memset(_counts, 0, sizeof(_counts));
        self.activeDesktop = 1;
        _layoutMaster = YES;
        self.isConnected = NO;
        _disconnectedShown = NO;
        self.statusTitle = nil;
        self.warningText = nil;
        self.warningToken = 0;
        self.serviceBusy = NO;
    }
    return self;
}

- (void)setup
{
    self.statusItem = [[NSStatusBar systemStatusBar]
        statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.font =
        [NSFont monospacedDigitSystemFontOfSize:13.0 weight:NSFontWeightMedium];
    self.statusItem.button.toolTip = @"bspm";
    [self refreshButtonTitle];
    [self rebuildMenu];

    __weak BarController *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        BarController *strongSelf = weakSelf;
        if (strongSelf != nil) {
            connect_and_read(strongSelf);
        }
    });
}

- (void)refreshButtonTitle
{
    if (!self.isConnected) {
        self.statusItem.button.title = @"[\u2014]";
        return;
    }
    if (self.warningText.length > 0) {
        self.statusItem.button.title =
            [NSString stringWithFormat:@"%@ · %@",
                                       self.statusTitle, self.warningText];
        return;
    }
    self.statusItem.button.title = self.statusTitle;
}

- (void)applyStatusLine:(NSString *)line
{
    const char *utf8 = [line UTF8String];
    if (utf8 == NULL) {
        return;
    }

    char buffer[512];
    snprintf(buffer, sizeof(buffer), "%s", utf8);

    char *save = NULL;
    char *token = strtok_r(buffer, " \t\r\n", &save);
    if (token == NULL) {
        return;
    }
    long active = strtol(token, NULL, 10);
    if (active < 1 || active > 9) {
        return;
    }
    token = strtok_r(NULL, " \t\r\n", &save);
    if (token == NULL) {
        return;
    }
    BOOL master = strcmp(token, "master") == 0;

    NSInteger counts[9] = {0};
    while ((token = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
        int desktop = 0;
        int windows = 0;
        if (sscanf(token, "%d:%d", &desktop, &windows) == 2 &&
            desktop >= 1 && desktop <= 9) {
            counts[desktop - 1] = windows;
        }
    }

    BOOL desktopChanged = (self.activeDesktop != (int)active);
    for (int i = 0; i < 9; i++) {
        _counts[i] = counts[i];
    }
    self.activeDesktop = (int)active;
    _layoutMaster = master;
    self.isConnected = YES;
    _disconnectedShown = NO;

    if (desktopChanged) {
        self.warningText = nil;
        self.warningToken++;
    }

    NSMutableString *title = [NSMutableString string];
    for (NSInteger i = 1; i <= 9; i++) {
        BOOL isActive = (i == self.activeDesktop);
        if (!isActive && _counts[i - 1] <= 0) {
            continue;
        }
        if (title.length > 0) {
            [title appendString:@" "];
        }
        if (isActive) {
            [title appendFormat:@"[%ld]", (long)i];
        } else {
            [title appendFormat:@"%ld", (long)i];
        }
    }
    if (title.length == 0) {
        [title appendString:@"[\u2014]"];
    }
    self.statusTitle = title;
    [self refreshButtonTitle];
    [self rebuildMenu];
}

- (void)showWarning:(NSString *)message
{
    if (message.length == 0) {
        return;
    }
    self.warningToken++;
    uint64_t token = self.warningToken;
    self.warningText = message;
    [self refreshButtonTitle];

    __weak BarController *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)(2.5 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        BarController *strongSelf = weakSelf;
        if (strongSelf != nil && strongSelf.warningToken == token) {
            strongSelf.warningText = nil;
            [strongSelf refreshButtonTitle];
        }
    });
}

- (void)setDisconnected
{
    self.isConnected = NO;
    self.warningText = nil;
    self.warningToken++;
    [self refreshButtonTitle];
    if (_disconnectedShown) {
        return;
    }
    _disconnectedShown = YES;
    self.activeDesktop = 0;
    memset(_counts, 0, sizeof(_counts));
    [self rebuildMenu];
}

- (void)rebuildMenu
{
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
    menu.autoenablesItems = NO;

    for (NSInteger i = 1; i <= 9; i++) {
        NSString *title = [NSString stringWithFormat:@"Desktop %ld  (%ld)",
                           (long)i, (long)_counts[i - 1]];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title
                                                      action:@selector(selectDesktop:)
                                               keyEquivalent:@""];
        item.target = self;
        item.tag = i;
        item.enabled = self.isConnected;
        item.state = (i == self.activeDesktop) ? NSControlStateValueOn
                                               : NSControlStateValueOff;
        [menu addItem:item];
    }

    [menu addItem:[NSMenuItem separatorItem]];

    NSString *layoutTitle = _layoutMaster ? @"Layout: Master (1:2)" : @"Layout: BSP";
    NSMenuItem *layoutItem = [[NSMenuItem alloc] initWithTitle:layoutTitle
                                                        action:@selector(toggleLayout:)
                                                 keyEquivalent:@""];
    layoutItem.target = self;
    layoutItem.enabled = self.isConnected;
    [menu addItem:layoutItem];

    [menu addItem:[NSMenuItem separatorItem]];

    if (self.isConnected) {
        NSMenuItem *restartItem = [[NSMenuItem alloc] initWithTitle:@"Restart bspm"
                                                             action:@selector(restartDaemon:)
                                                      keyEquivalent:@""];
        restartItem.target = self;
        restartItem.enabled = !self.serviceBusy;
        [menu addItem:restartItem];

        NSMenuItem *stopItem = [[NSMenuItem alloc] initWithTitle:@"Stop bspm"
                                                          action:@selector(stopDaemon:)
                                                   keyEquivalent:@""];
        stopItem.target = self;
        stopItem.enabled = !self.serviceBusy;
        [menu addItem:stopItem];
    } else {
        NSMenuItem *startItem = [[NSMenuItem alloc] initWithTitle:@"Start bspm"
                                                           action:@selector(startDaemon:)
                                                    keyEquivalent:@""];
        startItem.target = self;
        startItem.enabled = !self.serviceBusy;
        [menu addItem:startItem];
    }

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit bspm-bar"
                                                      action:@selector(quitApp:)
                                               keyEquivalent:@""];
    quitItem.target = self;
    [menu addItem:quitItem];

    self.statusItem.menu = menu;
}

- (void)selectDesktop:(NSMenuItem *)sender
{
    NSString *command = [NSString stringWithFormat:@"desktop -f %ld\n",
                         (long)sender.tag];
    [self sendCommand:command];
}

- (void)toggleLayout:(NSMenuItem *)sender
{
    (void)sender;
    [self sendCommand:_layoutMaster ? @"config layout bsp\n"
                                    : @"config layout master\n"];
}

- (void)stopDaemon:(NSMenuItem *)sender
{
    (void)sender;
    if (self.serviceBusy) {
        return;
    }
    self.serviceBusy = YES;
    [self rebuildMenu];
    __weak BarController *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        bool ok = quit_daemon_and_wait(5000);
        dispatch_async(dispatch_get_main_queue(), ^{
            BarController *strongSelf = weakSelf;
            if (strongSelf == nil) {
                return;
            }
            strongSelf.serviceBusy = NO;
            if (!ok) {
                [strongSelf showWarning:@"stop failed"];
            }
            [strongSelf rebuildMenu];
        });
    });
}

- (void)startDaemon:(NSMenuItem *)sender
{
    (void)sender;
    if (self.serviceBusy) {
        return;
    }
    self.serviceBusy = YES;
    [self rebuildMenu];
    __weak BarController *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        bool ok = launchctl_kickstart_bspm();
        dispatch_async(dispatch_get_main_queue(), ^{
            BarController *strongSelf = weakSelf;
            if (strongSelf == nil) {
                return;
            }
            strongSelf.serviceBusy = NO;
            if (!ok) {
                [strongSelf showWarning:@"start failed"];
            }
            [strongSelf rebuildMenu];
        });
    });
}

- (void)restartDaemon:(NSMenuItem *)sender
{
    (void)sender;
    if (self.serviceBusy) {
        return;
    }
    self.serviceBusy = YES;
    [self rebuildMenu];
    __weak BarController *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        bool stopped = quit_daemon_and_wait(5000);
        bool started = stopped ? launchctl_kickstart_bspm() : false;
        dispatch_async(dispatch_get_main_queue(), ^{
            BarController *strongSelf = weakSelf;
            if (strongSelf == nil) {
                return;
            }
            strongSelf.serviceBusy = NO;
            if (!stopped) {
                [strongSelf showWarning:@"stop failed"];
            } else if (!started) {
                [strongSelf showWarning:@"start failed"];
            }
            [strongSelf rebuildMenu];
        });
    });
}

- (void)quitApp:(NSMenuItem *)sender
{
    (void)sender;
    shutdown_active_socket();
    [NSApp terminate:nil];
}

- (void)sendCommand:(NSString *)command
{
    NSString *copy = [command copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        (void)send_command([copy UTF8String]);
    });
}

@end

static void schedule_reconnect(BarController *controller)
{
    if (atomic_load(&g_shutting_down)) {
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)RECONNECT_DELAY_SEC * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!atomic_load(&g_shutting_down)) {
            connect_and_read(controller);
        }
    });
}

static void connect_and_read(BarController *controller)
{
    if (atomic_load(&g_shutting_down)) {
        return;
    }

    int fd = open_socket_connection();
    if (fd < 0) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [controller setDisconnected];
        });
        schedule_reconnect(controller);
        return;
    }

    const char *subscribe = "subscribe\n";
    if (!write_all(fd, subscribe, strlen(subscribe))) {
        close(fd);
        dispatch_async(dispatch_get_main_queue(), ^{
            [controller setDisconnected];
        });
        schedule_reconnect(controller);
        return;
    }

    FILE *stream = fdopen(fd, "r");
    if (stream == NULL) {
        close(fd);
        dispatch_async(dispatch_get_main_queue(), ^{
            [controller setDisconnected];
        });
        schedule_reconnect(controller);
        return;
    }

    atomic_store(&g_active_socket_fd, fd);

    char line[512];
    while (fgets(line, sizeof(line), stream) != NULL) {
        size_t length = strlen(line);
        while (length > 0 && (line[length - 1] == '\n' ||
                              line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        if (length == 0) {
            continue;
        }
        if (strncmp(line, "warn ", 5) == 0) {
            const char *message = line + 5;
            while (*message == ' ' || *message == '\t') {
                message++;
            }
            if (*message != '\0') {
                NSString *warning = [NSString stringWithUTF8String:message];
                if (warning != nil) {
                    if (warning.length > 40) {
                        warning = [warning substringToIndex:40];
                    }
                    dispatch_async(dispatch_get_main_queue(), ^{
                        [controller showWarning:warning];
                        (void)warning;
                    });
                }
            }
            continue;
        }
        NSString *status = [NSString stringWithUTF8String:line];
        if (status == nil) {
            continue;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [controller applyStatusLine:status];
            (void)status;
        });
    }

    (void)atomic_exchange(&g_active_socket_fd, -1);
    fclose(stream);

    if (atomic_load(&g_shutting_down)) {
        return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        [controller setDisconnected];
    });
    schedule_reconnect(controller);
}

int main(void)
{
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);

        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];

        BarController *controller = [[BarController alloc] init];
        [controller setup];

        dispatch_source_t sigintSource =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0,
                                   dispatch_get_main_queue());
        dispatch_source_t sigtermSource =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
                                   dispatch_get_main_queue());
        controller.sigintSource = sigintSource;
        controller.sigtermSource = sigtermSource;

        dispatch_source_set_event_handler(sigintSource, ^{
            shutdown_active_socket();
            [NSApp terminate:nil];
        });
        dispatch_source_set_event_handler(sigtermSource, ^{
            shutdown_active_socket();
            [NSApp terminate:nil];
        });

        dispatch_resume(sigintSource);
        dispatch_resume(sigtermSource);

        [app run];
    }
    return 0;
}
