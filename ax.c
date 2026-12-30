#include "ax.h"
#include "park_geom.h"
#include "skylight.h"
#include "workspace.h"
#include <stdint.h>
#include <unistd.h>

#include <errno.h>
#include <libproc.h>
#include <sys/proc_info.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AX_MESSAGING_TIMEOUT_SEC 0.15f
#define AX_PID_BREAKER_CAP 32
#define AX_PID_FIRST_BLOCK_SEC 0.08
#define AX_PID_BLOCK_SEC 1.0
#define AX_PID_FAIL_RESET_SEC 10.0
#define AX_EUI_CACHE_CAP 64
#define AX_EUI_CACHE_TTL 10.0
#define AX_BATCH_EUI_MAX 16
#define AX_PENDING_EUI_MAX 16
#define AX_PENDING_EUI_MAX_RETRIES 5
#define AX_PENDING_EUI_MAX_AGE_SEC 30.0
#define AX_BATCH_RESTORE_BUDGET_SEC 0.30
#define AX_FLUSH_RESTORE_BUDGET_SEC 0.30
#define AX_PARK_DISPLAY_MAX 16

static const CFStringRef kAxNotifications[] = {
    kAXWindowCreatedNotification,
    kAXUIElementDestroyedNotification,
    kAXFocusedWindowChangedNotification,
    kAXApplicationActivatedNotification,
    kAXWindowMiniaturizedNotification,
    kAXWindowDeminiaturizedNotification,
};

#define AX_NOTIFICATION_COUNT (sizeof(kAxNotifications) / sizeof(kAxNotifications[0]))

typedef struct {
    pid_t pid;
    CFAbsoluteTime blocked_until;
    CFAbsoluteTime last_error_at;
    unsigned fail_count;
} AxPidBlock;

static AxPidBlock g_pid_blocks[AX_PID_BREAKER_CAP];
static bool g_pid_blocks_dirty = false;

static bool ax_pid_is_throttled(pid_t pid)
{
    if (pid <= 0 || !g_pid_blocks_dirty) {
        return false;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    bool throttled = false;
    bool any_live = false;
    for (size_t i = 0; i < AX_PID_BREAKER_CAP; i++) {
        if (g_pid_blocks[i].pid == 0) {
            continue;
        }
        if (g_pid_blocks[i].blocked_until <= now &&
            now - g_pid_blocks[i].last_error_at > AX_PID_FAIL_RESET_SEC) {
            g_pid_blocks[i].pid = 0;
            g_pid_blocks[i].blocked_until = 0.0;
            g_pid_blocks[i].last_error_at = 0.0;
            g_pid_blocks[i].fail_count = 0;
            continue;
        }
        any_live = true;
        if (g_pid_blocks[i].pid == pid &&
            now < g_pid_blocks[i].blocked_until) {
            throttled = true;
        }
    }
    if (!any_live) {
        g_pid_blocks_dirty = false;
    }
    return throttled;
}

bool ax_pid_is_throttled_status(pid_t pid)
{
    return ax_pid_is_throttled(pid);
}

bool ax_get_process_start_time(pid_t pid, uint64_t *out_sec,
                               uint64_t *out_usec)
{
    if (out_sec != NULL) {
        *out_sec = 0;
    }
    if (out_usec != NULL) {
        *out_usec = 0;
    }
    if (pid <= 0) {
        return false;
    }
    struct proc_bsdinfo info;
    memset(&info, 0, sizeof(info));
    int got = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info,
                           (int)sizeof(info));
    if (got != (int)sizeof(info)) {
        return false;
    }
    if ((pid_t)info.pbi_pid != pid) {
        return false;
    }
    if (out_sec != NULL) {
        *out_sec = info.pbi_start_tvsec;
    }
    if (out_usec != NULL) {
        *out_usec = info.pbi_start_tvusec;
    }
    return true;
}

static void ax_pid_clear_error(pid_t pid)
{
    if (pid <= 0 || !g_pid_blocks_dirty) {
        return;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    bool any_live = false;
    for (size_t i = 0; i < AX_PID_BREAKER_CAP; i++) {
        if (g_pid_blocks[i].pid == 0) {
            continue;
        }
        if (g_pid_blocks[i].pid == pid ||
            (g_pid_blocks[i].blocked_until <= now &&
             now - g_pid_blocks[i].last_error_at > AX_PID_FAIL_RESET_SEC)) {
            g_pid_blocks[i].pid = 0;
            g_pid_blocks[i].blocked_until = 0.0;
            g_pid_blocks[i].last_error_at = 0.0;
            g_pid_blocks[i].fail_count = 0;
            continue;
        }
        any_live = true;
    }
    if (!any_live) {
        g_pid_blocks_dirty = false;
    }
}

static void ax_pid_record_error(pid_t pid, AXError err)
{
    if (pid <= 0 || err != kAXErrorCannotComplete) {
        return;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    size_t slot = AX_PID_BREAKER_CAP;
    for (size_t i = 0; i < AX_PID_BREAKER_CAP; i++) {
        if (g_pid_blocks[i].pid == pid) {
            slot = i;
            break;
        }
    }
    if (slot == AX_PID_BREAKER_CAP) {
        for (size_t i = 0; i < AX_PID_BREAKER_CAP; i++) {
            if (g_pid_blocks[i].pid == 0 ||
                g_pid_blocks[i].blocked_until <= now) {
                slot = i;
                break;
            }
        }
    }
    if (slot == AX_PID_BREAKER_CAP) {
        slot = 0;
        for (size_t i = 1; i < AX_PID_BREAKER_CAP; i++) {
            if (g_pid_blocks[i].blocked_until <
                g_pid_blocks[slot].blocked_until) {
                slot = i;
            }
        }
    }
    unsigned prev_fails = 0;
    if (g_pid_blocks[slot].pid == pid &&
        now - g_pid_blocks[slot].last_error_at <= AX_PID_FAIL_RESET_SEC) {
        prev_fails = g_pid_blocks[slot].fail_count;
    }
    unsigned next_fails = prev_fails < 100u ? prev_fails + 1u : prev_fails;
    double block_sec = next_fails == 1u ? AX_PID_FIRST_BLOCK_SEC : AX_PID_BLOCK_SEC;
    g_pid_blocks[slot].pid = pid;
    g_pid_blocks[slot].fail_count = next_fails;
    g_pid_blocks[slot].last_error_at = now;
    g_pid_blocks[slot].blocked_until = now + block_sec;
    g_pid_blocks_dirty = true;
}

static void ax_note_result_for_element(AXUIElementRef element, AXError err)
{
    if (element == NULL) {
        return;
    }
    if (err == kAXErrorCannotComplete) {
        pid_t pid = 0;
        if (AXUIElementGetPid(element, &pid) == kAXErrorSuccess) {
            ax_pid_record_error(pid, err);
        }
    } else if (err == kAXErrorSuccess && g_pid_blocks_dirty) {
        pid_t pid = 0;
        if (AXUIElementGetPid(element, &pid) == kAXErrorSuccess) {
            ax_pid_clear_error(pid);
        }
    }
}

static void ax_set_messaging_timeout(AXUIElementRef ref);

AXError ax_copy_attribute_value(AXUIElementRef element, CFStringRef attribute,
                                CFTypeRef *out_value)
{
    if (element == NULL || attribute == NULL || out_value == NULL) {
        return kAXErrorIllegalArgument;
    }
    ax_set_messaging_timeout(element);
    AXError err = AXUIElementCopyAttributeValue(element, attribute, out_value);
    ax_note_result_for_element(element, err);
    return err;
}

static AXError ax_copy_attribute(AXUIElementRef element, CFStringRef attribute,
                                 CFTypeRef *out_value)
{
    return ax_copy_attribute_value(element, attribute, out_value);
}

static AXError ax_copy_attribute_pid(AXUIElementRef element,
                                     CFStringRef attribute,
                                     CFTypeRef *out_value, pid_t pid)
{
    if (element == NULL || attribute == NULL || out_value == NULL) {
        return kAXErrorIllegalArgument;
    }
    ax_set_messaging_timeout(element);
    AXError err = AXUIElementCopyAttributeValue(element, attribute, out_value);
    if (err == kAXErrorCannotComplete) {
        ax_pid_record_error(pid, err);
    } else if (err == kAXErrorSuccess) {
        ax_pid_clear_error(pid);
    }
    return err;
}

static AXError ax_set_attribute_pid(AXUIElementRef element,
                                    CFStringRef attribute,
                                    CFTypeRef value, pid_t pid)
{
    AXError err = AXUIElementSetAttributeValue(element, attribute, value);
    if (err == kAXErrorCannotComplete) {
        ax_pid_record_error(pid, err);
    } else if (err == kAXErrorSuccess) {
        ax_pid_clear_error(pid);
    }
    return err;
}

static AXError ax_is_attribute_settable(AXUIElementRef element,
                                        CFStringRef attribute,
                                        Boolean *settable)
{
    AXError err = AXUIElementIsAttributeSettable(element, attribute, settable);
    ax_note_result_for_element(element, err);
    return err;
}

static AXError ax_is_attribute_settable_pid(AXUIElementRef element,
                                            CFStringRef attribute,
                                            Boolean *settable, pid_t pid)
{
    AXError err = AXUIElementIsAttributeSettable(element, attribute, settable);
    if (err == kAXErrorCannotComplete) {
        ax_pid_record_error(pid, err);
    } else if (err == kAXErrorSuccess) {
        ax_pid_clear_error(pid);
    }
    return err;
}

typedef struct {
    pid_t pid;
    bool has_eui;
    CFAbsoluteTime checked_at;
} AxEuiCache;

static AxEuiCache g_eui_cache[64];

typedef struct {
    pid_t pid;
    unsigned retries;
    CFAbsoluteTime enqueued_at;
} AxPendingEui;

static AxPendingEui g_pending_eui[AX_PENDING_EUI_MAX];

static bool ax_pending_eui_contains(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    for (size_t i = 0; i < AX_PENDING_EUI_MAX; i++) {
        if (g_pending_eui[i].pid == pid) {
            return true;
        }
    }
    return false;
}

static bool ax_pending_eui_enqueue(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    size_t slot = AX_PENDING_EUI_MAX;
    for (size_t i = 0; i < AX_PENDING_EUI_MAX; i++) {
        if (g_pending_eui[i].pid == pid) {
            return true;
        }
        if (g_pending_eui[i].pid <= 0 && slot == AX_PENDING_EUI_MAX) {
            slot = i;
        }
    }
    if (slot == AX_PENDING_EUI_MAX) {
        return false;
    }
    g_pending_eui[slot].pid = pid;
    g_pending_eui[slot].retries = 0;
    g_pending_eui[slot].enqueued_at = CFAbsoluteTimeGetCurrent();
    return true;
}

static void ax_pending_eui_remove(pid_t pid)
{
    if (pid <= 0) {
        return;
    }
    for (size_t i = 0; i < AX_PENDING_EUI_MAX; i++) {
        if (g_pending_eui[i].pid == pid) {
            g_pending_eui[i].pid = 0;
            g_pending_eui[i].retries = 0;
            g_pending_eui[i].enqueued_at = 0.0;
        }
    }
}

static AxEuiCache *ax_eui_cache_slot(pid_t pid, CFAbsoluteTime now)
{
    for (size_t i = 0; i < AX_EUI_CACHE_CAP; i++) {
        if (g_eui_cache[i].pid == pid) {
            return &g_eui_cache[i];
        }
    }
    for (size_t i = 0; i < AX_EUI_CACHE_CAP; i++) {
        if (g_eui_cache[i].checked_at == 0.0 ||
            now - g_eui_cache[i].checked_at >= AX_EUI_CACHE_TTL) {
            return &g_eui_cache[i];
        }
    }
    size_t oldest = 0;
    for (size_t i = 1; i < AX_EUI_CACHE_CAP; i++) {
        if (g_eui_cache[i].checked_at < g_eui_cache[oldest].checked_at) {
            oldest = i;
        }
    }
    return &g_eui_cache[oldest];
}

static bool ax_eui_cache_lookup(pid_t pid, CFAbsoluteTime now,
                                bool *out_has_eui)
{
    for (size_t i = 0; i < AX_EUI_CACHE_CAP; i++) {
        if (g_eui_cache[i].pid != pid || g_eui_cache[i].checked_at == 0.0) {
            continue;
        }
        CFAbsoluteTime age = now - g_eui_cache[i].checked_at;
        if (age >= 0.0 && age < AX_EUI_CACHE_TTL) {
            if (!g_eui_cache[i].has_eui &&
                ax_pending_eui_contains(pid)) {
                return false;
            }
            if (out_has_eui != NULL) {
                *out_has_eui = g_eui_cache[i].has_eui;
            }
            return true;
        }
        return false;
    }
    return false;
}

static void ax_eui_cache_store(pid_t pid, bool has_eui, CFAbsoluteTime now)
{
    if (pid <= 0) {
        return;
    }
    if (!has_eui && ax_pending_eui_contains(pid)) {
        return;
    }
    AxEuiCache *entry = ax_eui_cache_slot(pid, now);
    entry->pid = pid;
    entry->has_eui = has_eui;
    entry->checked_at = now;
}

static void ax_eui_cache_invalidate(pid_t pid)
{
    for (size_t i = 0; i < AX_EUI_CACHE_CAP; i++) {
        if (g_eui_cache[i].pid == pid) {
            g_eui_cache[i].checked_at = 0.0;
            return;
        }
    }
}

static int g_batch_depth = 0;
static pid_t g_batch_eui_pids[16];
static size_t g_batch_eui_count = 0;

static bool ax_batch_contains_pid(pid_t pid)
{
    for (size_t i = 0; i < g_batch_eui_count; i++) {
        if (g_batch_eui_pids[i] == pid) {
            return true;
        }
    }
    return false;
}

struct AxObserverHandle {
    AXObserverRef observer;
    AXUIElementRef app;
    CFRunLoopSourceRef source;
    pid_t pid;
    AxEventCallback callback;
    void *context;
};

static void ax_set_messaging_timeout(AXUIElementRef ref)
{
    if (ref != NULL) {
        (void)AXUIElementSetMessagingTimeout(ref, AX_MESSAGING_TIMEOUT_SEC);
    }
}

AXUIElementRef ax_create_application(pid_t pid)
{
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    ax_set_messaging_timeout(app);
    return app;
}

AXUIElementRef ax_create_system_wide(void)
{
    AXUIElementRef system = AXUIElementCreateSystemWide();
    ax_set_messaging_timeout(system);
    return system;
}

bool ax_pid_is_hidden(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    AXUIElementRef app = ax_create_application(pid);
    if (app == NULL) {
        return false;
    }
    CFTypeRef hidden_ref = NULL;
    bool hidden = false;
    AXError err = ax_copy_attribute_pid(app, kAXHiddenAttribute,
                                        &hidden_ref, pid);
    if (err == kAXErrorSuccess && hidden_ref != NULL) {
        if (CFGetTypeID(hidden_ref) == CFBooleanGetTypeID()) {
            hidden = CFBooleanGetValue((CFBooleanRef)hidden_ref) == true;
        }
    }
    if (hidden_ref != NULL) {
        CFRelease(hidden_ref);
    }
    CFRelease(app);
    return hidden;
}

static void ax_eui_finish_disable(pid_t pid, AXUIElementRef app,
                                  AXUIElementRef *out_restore_app)
{
    AXError err = ax_set_attribute_pid(app, CFSTR("AXEnhancedUserInterface"),
                                       kCFBooleanFalse, pid);
    if (err == kAXErrorSuccess) {
        if (g_batch_depth > 0 && g_batch_eui_count < AX_BATCH_EUI_MAX) {
            g_batch_eui_pids[g_batch_eui_count++] = pid;
            CFRelease(app);
            return;
        }
        if (out_restore_app != NULL) {
            *out_restore_app = app;
            return;
        }
        if (!ax_pending_eui_enqueue(pid)) {
            (void)ax_set_attribute_pid(app, CFSTR("AXEnhancedUserInterface"),
                                       kCFBooleanTrue, pid);
            CFRelease(app);
            return;
        }
    }
    CFRelease(app);
}

static void ax_eui_disable(pid_t pid, AXUIElementRef *out_restore_app)
{
    if (out_restore_app != NULL) {
        *out_restore_app = NULL;
    }
    if (pid <= 0 || ax_batch_contains_pid(pid)) {
        return;
    }
    if (ax_pid_is_throttled(pid)) {
        return;
    }

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    bool has_eui = false;
    bool fresh = ax_eui_cache_lookup(pid, now, &has_eui);
    if (fresh) {
        if (!has_eui) {
            return;
        }
        AXUIElementRef app = ax_create_application(pid);
        if (app != NULL) {
            ax_eui_finish_disable(pid, app, out_restore_app);
        }
        return;
    }

    AXUIElementRef app = ax_create_application(pid);
    if (app == NULL) {
        return;
    }
    CFTypeRef eui_ref = NULL;
    AXError err = ax_copy_attribute_pid(app, CFSTR("AXEnhancedUserInterface"),
                                        &eui_ref, pid);
    if (err == kAXErrorSuccess) {
        bool value_true = false;
        if (eui_ref != NULL && CFGetTypeID(eui_ref) == CFBooleanGetTypeID()) {
            value_true = CFBooleanGetValue((CFBooleanRef)eui_ref) == true;
        }
        if (eui_ref != NULL) {
            CFRelease(eui_ref);
        }
        ax_eui_cache_store(pid, value_true, CFAbsoluteTimeGetCurrent());
        has_eui = value_true;
    } else if (err == kAXErrorAttributeUnsupported ||
               err == kAXErrorNoValue) {
        if (eui_ref != NULL) {
            CFRelease(eui_ref);
        }
        ax_eui_cache_store(pid, false, CFAbsoluteTimeGetCurrent());
        has_eui = false;
    } else {
        if (eui_ref != NULL) {
            CFRelease(eui_ref);
        }
        CFRelease(app);
        return;
    }

    if (!has_eui) {
        CFRelease(app);
        return;
    }
    ax_eui_finish_disable(pid, app, out_restore_app);
}

void ax_batch_begin(void)
{
    g_batch_depth++;
}

void ax_batch_end(void)
{
    if (g_batch_depth <= 0) {
        return;
    }
    g_batch_depth--;
    if (g_batch_depth > 0) {
        return;
    }

    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    bool stop_attempts = false;
    for (size_t i = 0; i < g_batch_eui_count; i++) {
        pid_t pid = g_batch_eui_pids[i];
        if (pid <= 0) {
            continue;
        }
        if (stop_attempts ||
            CFAbsoluteTimeGetCurrent() - start >= AX_BATCH_RESTORE_BUDGET_SEC) {
            stop_attempts = true;
            ax_eui_cache_invalidate(pid);
            (void)ax_pending_eui_enqueue(pid);
            continue;
        }
        if (ax_pid_is_throttled(pid)) {
            ax_eui_cache_invalidate(pid);
            (void)ax_pending_eui_enqueue(pid);
            continue;
        }
        AXUIElementRef app = ax_create_application(pid);
        if (app == NULL) {
            ax_eui_cache_invalidate(pid);
            (void)ax_pending_eui_enqueue(pid);
            continue;
        }
        AXError err = ax_set_attribute_pid(app, CFSTR("AXEnhancedUserInterface"),
                                           kCFBooleanTrue, pid);
        CFRelease(app);
        if (err == kAXErrorSuccess) {
            ax_pending_eui_remove(pid);
            ax_eui_cache_store(pid, true, CFAbsoluteTimeGetCurrent());
        } else if (err == kAXErrorInvalidUIElement) {
            ax_pending_eui_remove(pid);
            ax_eui_cache_invalidate(pid);
        } else {
            ax_eui_cache_invalidate(pid);
            (void)ax_pending_eui_enqueue(pid);
            if (err == kAXErrorCannotComplete) {
                stop_attempts = true;
            }
        }
    }
    g_batch_eui_count = 0;
}

static void ax_restore_eui(pid_t pid, AXUIElementRef restore_app)
{
    if (restore_app == NULL) {
        return;
    }
    AXError err = ax_set_attribute_pid(restore_app,
                                       CFSTR("AXEnhancedUserInterface"),
                                       kCFBooleanTrue, pid);
    CFRelease(restore_app);
    if (err == kAXErrorSuccess) {
        ax_pending_eui_remove(pid);
        ax_eui_cache_store(pid, true, CFAbsoluteTimeGetCurrent());
    } else if (err == kAXErrorInvalidUIElement) {
        ax_pending_eui_remove(pid);
        ax_eui_cache_invalidate(pid);
    } else {
        ax_eui_cache_invalidate(pid);
        (void)ax_pending_eui_enqueue(pid);
    }
}

size_t ax_pending_eui_restore_count(void)
{
    size_t count = 0;
    for (size_t i = 0; i < AX_PENDING_EUI_MAX; i++) {
        if (g_pending_eui[i].pid > 0) {
            count++;
        }
    }
    return count;
}

static bool ax_pid_is_dead(pid_t pid)
{
    if (pid <= 0) {
        return true;
    }
    return kill(pid, 0) != 0 && errno == ESRCH;
}

size_t ax_flush_pending_eui_restores(void)
{
    pid_t pids[AX_PENDING_EUI_MAX];
    size_t count = 0;
    for (size_t i = 0; i < AX_PENDING_EUI_MAX; i++) {
        if (g_pending_eui[i].pid > 0) {
            pids[count++] = g_pending_eui[i].pid;
        }
    }
    if (count == 0) {
        return 0;
    }

    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    bool stop_attempts = false;
    size_t restored = 0;

    for (size_t i = 0; i < count; i++) {
        pid_t pid = pids[i];
        AxPendingEui *entry = NULL;
        for (size_t j = 0; j < AX_PENDING_EUI_MAX; j++) {
            if (g_pending_eui[j].pid == pid) {
                entry = &g_pending_eui[j];
                break;
            }
        }
        if (entry == NULL) {
            continue;
        }
        if (ax_pid_is_dead(pid)) {
            ax_pending_eui_remove(pid);
            ax_eui_cache_invalidate(pid);
            continue;
        }
        if (stop_attempts ||
            CFAbsoluteTimeGetCurrent() - start >= AX_FLUSH_RESTORE_BUDGET_SEC) {
            continue;
        }
        if (ax_pid_is_throttled(pid)) {
            if (CFAbsoluteTimeGetCurrent() - entry->enqueued_at >=
                AX_PENDING_EUI_MAX_AGE_SEC) {
                ax_pending_eui_remove(pid);
                ax_eui_cache_invalidate(pid);
            }
            continue;
        }
        AXUIElementRef app = ax_create_application(pid);
        if (app == NULL) {
            entry->retries++;
            if (entry->retries >= AX_PENDING_EUI_MAX_RETRIES) {
                ax_pending_eui_remove(pid);
                ax_eui_cache_invalidate(pid);
            }
            continue;
        }
        AXError err = ax_set_attribute_pid(app, CFSTR("AXEnhancedUserInterface"),
                                           kCFBooleanTrue, pid);
        CFRelease(app);
        if (err == kAXErrorSuccess) {
            ax_pending_eui_remove(pid);
            ax_eui_cache_store(pid, true, CFAbsoluteTimeGetCurrent());
            restored++;
        } else if (err == kAXErrorInvalidUIElement ||
                   err == kAXErrorIllegalArgument) {
            ax_pending_eui_remove(pid);
            ax_eui_cache_invalidate(pid);
        } else {
            ax_eui_cache_invalidate(pid);
            entry->retries++;
            if (entry->retries >= AX_PENDING_EUI_MAX_RETRIES) {
                ax_pending_eui_remove(pid);
            }
            if (err == kAXErrorCannotComplete) {
                stop_attempts = true;
            }
        }
    }
    return restored;
}

bool ax_check_permissions(void)
{
    const void *keys[] = { kAXTrustedCheckOptionPrompt };
    const void *values[] = { kCFBooleanTrue };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault,
                                                  keys,
                                                  values,
                                                  1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);

    Boolean trusted = false;
    if (options != NULL) {
        trusted = AXIsProcessTrustedWithOptions(options);
        CFRelease(options);
    } else {
        trusted = AXIsProcessTrusted();
    }

    if (!trusted) {
        fputs("bspm: Accessibility permissions are required.\n"
              "Grant access in System Settings > Privacy & Security > Accessibility and restart bspm.\n",
              stderr);
        return false;
    }
    return true;
}

static void copy_cfstring_utf8(CFTypeRef value, char *dst, size_t cap)
{
    if (value == NULL || dst == NULL || cap == 0 ||
        CFGetTypeID(value) != CFStringGetTypeID()) {
        return;
    }
    if (!CFStringGetCString((CFStringRef)value, dst, (CFIndex)cap,
                            kCFStringEncodingUTF8)) {
        dst[0] = '\0';
    }
}

static bool find_bundle_path(const char *path, char *out_bundle, size_t out_cap)
{
    if (path == NULL || path[0] == '\0' || out_bundle == NULL || out_cap == 0) {
        return false;
    }
    const char *begin = path;
    const char *end = path + strlen(path);
    while (end > begin) {
        const char *component_end = end;
        const char *slash = component_end;
        while (slash > begin && slash[-1] != '/') {
            slash--;
        }
        size_t component_len = (size_t)(component_end - slash);
        if (component_len > 4 &&
            memcmp(component_end - 4, ".app", 4) == 0) {
            size_t bundle_len = (size_t)(component_end - begin);
            if (bundle_len >= out_cap) {
                bundle_len = out_cap - 1;
            }
            memcpy(out_bundle, begin, bundle_len);
            out_bundle[bundle_len] = '\0';
            return true;
        }
        if (slash == begin) {
            break;
        }
        end = slash - 1;
    }
    return false;
}

bool ax_get_app_info(pid_t pid, AxAppInfo *out_info)
{
    if (out_info == NULL || pid <= 0) {
        return false;
    }
    memset(out_info, 0, sizeof(*out_info));

    char path[PROC_PIDPATHINFO_MAXSIZE];
    path[0] = '\0';
    int path_len = proc_pidpath(pid, path, sizeof(path));
    bool have_path = path_len > 0;
    if (have_path) {
        if ((size_t)path_len >= sizeof(path)) {
            path_len = (int)sizeof(path) - 1;
        }
        path[path_len] = '\0';
    }

    if (have_path) {
        char bundle_path[PROC_PIDPATHINFO_MAXSIZE];
        if (find_bundle_path(path, bundle_path, sizeof(bundle_path))) {
            CFURLRef url = CFURLCreateFromFileSystemRepresentation(
                kCFAllocatorDefault, (const UInt8 *)bundle_path,
                (CFIndex)strlen(bundle_path), true);
            if (url != NULL) {
                CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
                if (info != NULL) {
                    CFTypeRef bundle_id = CFDictionaryGetValue(info, kCFBundleIdentifierKey);
                    copy_cfstring_utf8(bundle_id, out_info->bundle_id,
                                       sizeof(out_info->bundle_id));

                    CFTypeRef display_name = CFDictionaryGetValue(
                        info, CFSTR("CFBundleDisplayName"));
                    copy_cfstring_utf8(display_name, out_info->app_name,
                                       sizeof(out_info->app_name));
                    if (out_info->app_name[0] == '\0') {
                        CFTypeRef bundle_name = CFDictionaryGetValue(
                            info, kCFBundleNameKey);
                        copy_cfstring_utf8(bundle_name, out_info->app_name,
                                           sizeof(out_info->app_name));
                    }
                    CFRelease(info);
                }
                CFRelease(url);
            }
        }
    }

    if (out_info->app_name[0] == '\0') {
        AXUIElementRef app = ax_create_application(pid);
        if (app != NULL) {
            CFTypeRef title_ref = NULL;
            if (ax_copy_attribute(app, kAXTitleAttribute, &title_ref) == kAXErrorSuccess &&
                title_ref != NULL) {
                copy_cfstring_utf8(title_ref, out_info->app_name,
                                   sizeof(out_info->app_name));
                CFRelease(title_ref);
            } else if (title_ref != NULL) {
                CFRelease(title_ref);
            }
            CFRelease(app);
        }
    }

    if (out_info->app_name[0] == '\0' && have_path) {
        const char *base = strrchr(path, '/');
        base = (base != NULL) ? base + 1 : path;
        snprintf(out_info->app_name, sizeof(out_info->app_name), "%s", base);
    }

    return out_info->app_name[0] != '\0' || out_info->bundle_id[0] != '\0';
}

bool ax_get_window_title(AXUIElementRef window, char *out_buf, size_t out_cap)
{
    if (window == NULL || out_buf == NULL || out_cap == 0) {
        return false;
    }
    out_buf[0] = '\0';
    ax_set_messaging_timeout(window);

    CFTypeRef title_ref = NULL;
    bool ok = false;
    if (ax_copy_attribute(window, kAXTitleAttribute, &title_ref) == kAXErrorSuccess &&
        title_ref != NULL) {
        if (CFGetTypeID(title_ref) == CFStringGetTypeID() &&
            CFStringGetCString((CFStringRef)title_ref, out_buf, (CFIndex)out_cap,
                               kCFStringEncodingUTF8) &&
            out_buf[0] != '\0') {
            ok = true;
        }
        CFRelease(title_ref);
    } else if (title_ref != NULL) {
        CFRelease(title_ref);
    }
    return ok;
}

static bool dict_get_int64(CFDictionaryRef dict, CFStringRef key, int64_t *out)
{
    CFTypeRef value = CFDictionaryGetValue(dict, key);
    if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID()) {
        return false;
    }
    return CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, out) != 0;
}

typedef struct {
    uint32_t window_id;
    pid_t pid;
    CGRect bounds;
    bool used;
} CgWindow;

static double abs_double(double value)
{
    return value < 0.0 ? -value : value;
}

static CgWindow *find_cg_window_by_id(CgWindow *candidates, size_t count,
                                      pid_t pid, uint32_t window_id)
{
    for (size_t i = 0; i < count; i++) {
        if (!candidates[i].used && candidates[i].pid == pid &&
            candidates[i].window_id == window_id) {
            return &candidates[i];
        }
    }
    return NULL;
}

static CgWindow *match_cg_window(CgWindow *candidates, size_t count,
                                 pid_t pid, CGRect frame)
{
    CgWindow *best = NULL;
    double best_score = 0.0;

    for (size_t i = 0; i < count; i++) {
        CgWindow *candidate = &candidates[i];
        if (candidate->used || candidate->pid != pid) {
            continue;
        }

        double dx = abs_double(candidate->bounds.origin.x - frame.origin.x);
        double dy = abs_double(candidate->bounds.origin.y - frame.origin.y);
        double dw = abs_double(candidate->bounds.size.width - frame.size.width);
        double dh = abs_double(candidate->bounds.size.height - frame.size.height);
        double max_diff = dx;
        if (dy > max_diff) {
            max_diff = dy;
        }
        if (dw > max_diff) {
            max_diff = dw;
        }
        if (dh > max_diff) {
            max_diff = dh;
        }

        if (max_diff <= 32.0) {
            double score = dx + dy + dw + dh;
            if (best == NULL || score < best_score) {
                best = candidate;
                best_score = score;
            }
        }
    }

    if (best != NULL) {
        best->used = true;
        return best;
    }

    /* If there is only one candidate left for this pid, use it as a fallback. */
    CgWindow *only = NULL;
    size_t remaining = 0;
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].used || candidates[i].pid != pid) {
            continue;
        }
        only = &candidates[i];
        remaining++;
        if (remaining > 1) {
            break;
        }
    }
    if (remaining == 1 && only != NULL) {
        only->used = true;
        return only;
    }
    return NULL;
}

bool ax_get_window_id(AXUIElementRef window, uint32_t *out_wid)
{
    return sl_ax_get_window_id(window, out_wid);
}

static bool copy_ax_frame(AXUIElementRef window, CGRect *out_frame)
{
    if (window == NULL || out_frame == NULL) {
        return false;
    }
    uint32_t wid = 0;
    if (sl_ax_get_window_id(window, &wid) &&
        sl_get_window_bounds(wid, out_frame)) {
        return true;
    }
    CFTypeRef position_ref = NULL;
    CFTypeRef size_ref = NULL;
    CGPoint origin = {0.0, 0.0};
    CGSize size = {0.0, 0.0};
    bool ok = false;

    if (ax_copy_attribute(window, kAXPositionAttribute, &position_ref) != kAXErrorSuccess ||
        position_ref == NULL || CFGetTypeID(position_ref) != AXValueGetTypeID()) {
        goto cleanup;
    }
    if (!AXValueGetValue((AXValueRef)position_ref, kAXValueCGPointType, &origin)) {
        goto cleanup;
    }

    if (ax_copy_attribute(window, kAXSizeAttribute, &size_ref) != kAXErrorSuccess ||
        size_ref == NULL || CFGetTypeID(size_ref) != AXValueGetTypeID()) {
        goto cleanup;
    }
    if (!AXValueGetValue((AXValueRef)size_ref, kAXValueCGSizeType, &size)) {
        goto cleanup;
    }

    if (!(size.width > 0.0) || !(size.height > 0.0)) {
        goto cleanup;
    }

    *out_frame = CGRectMake(origin.x, origin.y, size.width, size.height);
    ok = true;

cleanup:
    if (position_ref != NULL) {
        CFRelease(position_ref);
    }
    if (size_ref != NULL) {
        CFRelease(size_ref);
    }
    return ok;
}

bool ax_get_window_frame(AXUIElementRef window, double *x, double *y,
                         double *w, double *h)
{
    if (window == NULL || x == NULL || y == NULL || w == NULL || h == NULL) {
        return false;
    }
    ax_set_messaging_timeout(window);
    CGRect frame;
    if (!copy_ax_frame(window, &frame)) {
        return false;
    }
    *x = frame.origin.x;
    *y = frame.origin.y;
    *w = frame.size.width;
    *h = frame.size.height;
    return true;
}

bool ax_get_window_size_live(AXUIElementRef window,
                             double *width, double *height)
{
    if (window == NULL) {
        return false;
    }
    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }
    if (ax_pid_is_throttled(pid)) {
        return false;
    }
    ax_set_messaging_timeout(window);
    CFTypeRef size_ref = NULL;
    CGSize size = {0.0, 0.0};
    AXError err = ax_copy_attribute_pid(window, kAXSizeAttribute,
                                        &size_ref, pid);
    bool ok = (err == kAXErrorSuccess &&
               size_ref != NULL &&
               CFGetTypeID(size_ref) == AXValueGetTypeID() &&
               AXValueGetValue((AXValueRef)size_ref, kAXValueCGSizeType, &size));
    if (size_ref != NULL) {
        CFRelease(size_ref);
    }
    if (!ok || !(size.width > 0.0) || !(size.height > 0.0)) {
        return false;
    }
    if (width != NULL) {
        *width = size.width;
    }
    if (height != NULL) {
        *height = size.height;
    }
    return true;
}

bool ax_window_is_fullscreen(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }
    ax_set_messaging_timeout(window);
    CFTypeRef fullscreen_ref = NULL;
    bool fullscreen = false;
    if (ax_copy_attribute(window, CFSTR("AXFullScreen"), &fullscreen_ref) == kAXErrorSuccess &&
        fullscreen_ref != NULL) {
        if (CFGetTypeID(fullscreen_ref) == CFBooleanGetTypeID()) {
            fullscreen = CFBooleanGetValue((CFBooleanRef)fullscreen_ref) == true;
        }
        CFRelease(fullscreen_ref);
    } else if (fullscreen_ref != NULL) {
        CFRelease(fullscreen_ref);
    }
    return fullscreen;
}

bool ax_window_is_minimized(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }
    ax_set_messaging_timeout(window);
    CFTypeRef minimized_ref = NULL;
    bool minimized = false;
    if (ax_copy_attribute(window, kAXMinimizedAttribute, &minimized_ref) == kAXErrorSuccess &&
        minimized_ref != NULL) {
        if (CFGetTypeID(minimized_ref) == CFBooleanGetTypeID()) {
            minimized = CFBooleanGetValue((CFBooleanRef)minimized_ref) == true;
        }
        CFRelease(minimized_ref);
    } else if (minimized_ref != NULL) {
        CFRelease(minimized_ref);
    }
    return minimized;
}

void ax_probe_window(AXUIElementRef window, bool *out_valid, bool *out_alive)
{
    if (window == NULL) {
        if (out_valid != NULL) {
            *out_valid = false;
        }
        if (out_alive != NULL) {
            *out_alive = false;
        }
        return;
    }
    ax_set_messaging_timeout(window);
    CFTypeRef role_ref = NULL;
    AXError error = ax_copy_attribute(window, kAXRoleAttribute, &role_ref);
    if (role_ref != NULL) {
        CFRelease(role_ref);
    }
    if (out_valid != NULL) {
        *out_valid = (error != kAXErrorInvalidUIElement &&
                      error != kAXErrorNoValue);
    }
    if (out_alive != NULL) {
        *out_alive = (error == kAXErrorSuccess);
    }
}

bool ax_window_is_alive(AXUIElementRef window)
{
    bool valid = false;
    bool alive = false;
    ax_probe_window(window, &valid, &alive);
    return alive;
}

bool ax_is_window_valid(AXUIElementRef window)
{
    bool valid = false;
    bool alive = false;
    ax_probe_window(window, &valid, &alive);
    return valid;
}

static bool ax_window_is_manageable(AXUIElementRef window, CGRect *out_frame)
{
    if (window == NULL) {
        return false;
    }
    ax_set_messaging_timeout(window);
    if (ax_window_is_fullscreen(window)) {
        return false;
    }

    CFTypeRef role_ref = NULL;
    AXError role_err = ax_copy_attribute(window, kAXRoleAttribute, &role_ref);
    bool is_window = role_err == kAXErrorSuccess &&
                     role_ref != NULL &&
                     CFGetTypeID(role_ref) == CFStringGetTypeID() &&
                     CFEqual(role_ref, kAXWindowRole);
    if (role_ref != NULL) {
        CFRelease(role_ref);
    }
    if (!is_window) {
        return false;
    }

    Boolean settable = false;
    if (ax_is_attribute_settable(window, kAXSizeAttribute, &settable) != kAXErrorSuccess ||
        !settable) {
        return false;
    }
    settable = false;
    if (ax_is_attribute_settable(window, kAXPositionAttribute, &settable) != kAXErrorSuccess ||
        !settable) {
        return false;
    }

    if (!copy_ax_frame(window, out_frame)) {
        return false;
    }
    if (out_frame->size.width < 350.0 || out_frame->size.height < 250.0) {
        return false;
    }

    CFTypeRef minimize_ref = NULL;
    AXError min_err = ax_copy_attribute(window, kAXMinimizeButtonAttribute, &minimize_ref);
    bool has_minimize = (min_err == kAXErrorSuccess && minimize_ref != NULL);
    if (minimize_ref != NULL) {
        CFRelease(minimize_ref);
    }
    if (!has_minimize) {
        CFTypeRef subrole_ref = NULL;
        bool is_standard =
            ax_copy_attribute(window, kAXSubroleAttribute, &subrole_ref) == kAXErrorSuccess &&
            subrole_ref != NULL &&
            CFGetTypeID(subrole_ref) == CFStringGetTypeID() &&
            CFEqual((CFStringRef)subrole_ref, kAXStandardWindowSubrole);
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        if (!is_standard) {
            return false;
        }
    }

    CFTypeRef title_ref = NULL;
    if (ax_copy_attribute(window, kAXTitleAttribute, &title_ref) == kAXErrorSuccess &&
        title_ref != NULL) {
        bool is_pip = false;
        if (CFGetTypeID(title_ref) == CFStringGetTypeID()) {
            CFStringRef title = (CFStringRef)title_ref;
            CFStringRef pip_english = CFSTR("Picture-in-Picture");
            CFStringRef pip_russian = CFSTR("Картинка в картинке");
            if (CFStringFind(title, pip_english, kCFCompareCaseInsensitive).location != kCFNotFound ||
                CFStringFind(title, pip_russian, kCFCompareCaseInsensitive).location != kCFNotFound) {
                is_pip = true;
            }
        }
        CFRelease(title_ref);
        if (is_pip) {
            return false;
        }
    } else if (title_ref != NULL) {
        CFRelease(title_ref);
    }
    return true;
}

bool ax_window_is_manageable_element(AXUIElementRef window, CGRect *out_frame)
{
    CGRect local_frame = CGRectZero;
    return ax_window_is_manageable(window, out_frame != NULL ? out_frame : &local_frame);
}

static bool ax_window_list_push(AxWindowList *list, uint32_t window_id,
                                pid_t pid, AXUIElementRef element)
{
    AxWindow *grown = realloc(list->windows, (list->count + 1) * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    list->windows = grown;
    list->windows[list->count].window_id = window_id;
    list->windows[list->count].pid = pid;
    list->windows[list->count].element = (AXUIElementRef)CFRetain(element);
    list->count++;
    return true;
}

static void collect_windows_for_pid(pid_t pid, CgWindow *candidates, size_t candidate_count,
                                    AxWindowList *list)
{
    AXUIElementRef app = ax_create_application(pid);
    if (app == NULL) {
        return;
    }

    CFTypeRef hidden_ref = NULL;
    if (ax_copy_attribute_pid(app, kAXHiddenAttribute, &hidden_ref, pid) ==
            kAXErrorSuccess &&
        hidden_ref != NULL) {
        bool hidden =
            CFGetTypeID(hidden_ref) == CFBooleanGetTypeID() &&
            CFBooleanGetValue((CFBooleanRef)hidden_ref) == true;
        CFRelease(hidden_ref);
        if (hidden) {
            CFRelease(app);
            return;
        }
    } else if (hidden_ref != NULL) {
        CFRelease(hidden_ref);
    }

    CFTypeRef windows_ref = NULL;
    if (ax_copy_attribute_pid(app, kAXWindowsAttribute, &windows_ref, pid) != kAXErrorSuccess ||
        windows_ref == NULL || CFGetTypeID(windows_ref) != CFArrayGetTypeID()) {
        if (windows_ref != NULL) {
            CFRelease(windows_ref);
        }
        CFRelease(app);
        return;
    }

    CFArrayRef ax_windows = (CFArrayRef)windows_ref;
    CFIndex ax_count = CFArrayGetCount(ax_windows);
    for (CFIndex i = 0; i < ax_count; i++) {
        AXUIElementRef window = (AXUIElementRef)CFArrayGetValueAtIndex(ax_windows, i);
        if (window == NULL || CFGetTypeID(window) != AXUIElementGetTypeID()) {
            continue;
        }
        ax_set_messaging_timeout(window);

        uint32_t direct_wid = 0;
        CgWindow *exact = NULL;
        if (sl_ax_get_window_id(window, &direct_wid) && direct_wid != 0) {
            exact = find_cg_window_by_id(candidates, candidate_count, pid,
                                         direct_wid);
            if (exact == NULL) {
                continue;
            }
            if (exact->bounds.size.width < 350.0 ||
                exact->bounds.size.height < 250.0) {
                continue;
            }
        }

        CGRect frame;
        if (!ax_window_is_manageable(window, &frame)) {
            continue;
        }

        CgWindow *match = exact;
        if (match != NULL) {
            match->used = true;
        } else {
            match = match_cg_window(candidates, candidate_count, pid, frame);
            if (match == NULL) {
                continue;
            }
        }
        ax_window_list_push(list, match->window_id, pid, window);
    }

    CFRelease(windows_ref);
    CFRelease(app);
}

AXUIElementRef ax_copy_window_ref(pid_t pid, uint32_t window_id)
{
    if (pid <= 0 || window_id == 0) {
        return NULL;
    }
    AXUIElementRef app = ax_create_application(pid);
    if (app == NULL) {
        return NULL;
    }
    CFTypeRef windows_ref = NULL;
    AXError err = ax_copy_attribute_pid(app, kAXWindowsAttribute,
                                        &windows_ref, pid);
    if (err != kAXErrorSuccess || windows_ref == NULL ||
        CFGetTypeID(windows_ref) != CFArrayGetTypeID()) {
        if (windows_ref != NULL) {
            CFRelease(windows_ref);
        }
        CFRelease(app);
        return NULL;
    }
    AXUIElementRef found = NULL;
    CFArrayRef ax_windows = (CFArrayRef)windows_ref;
    CFIndex count = CFArrayGetCount(ax_windows);
    for (CFIndex i = 0; i < count; i++) {
        AXUIElementRef window =
            (AXUIElementRef)CFArrayGetValueAtIndex(ax_windows, i);
        if (window == NULL || CFGetTypeID(window) != AXUIElementGetTypeID()) {
            continue;
        }
        ax_set_messaging_timeout(window);
        uint32_t wid = 0;
        if (sl_ax_get_window_id(window, &wid) && wid == window_id) {
            found = (AXUIElementRef)CFRetain(window);
            break;
        }
    }
    CFRelease(windows_ref);
    CFRelease(app);
    return found;
}

static int cmp_uint32(const void *a, const void *b)
{
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

bool ax_collect_manageable_window_ids(uint32_t *out_ids, size_t capacity,
                                      size_t *out_count)
{
    if (out_ids == NULL || out_count == NULL || capacity == 0) {
        return false;
    }
    *out_count = 0;
    CFArrayRef cg_list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (cg_list == NULL) {
        return false;
    }
    pid_t self_pid = getpid();
    CFIndex count = CFArrayGetCount(cg_list);
    size_t n = 0;
    bool overflow = false;
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info =
            (CFDictionaryRef)CFArrayGetValueAtIndex(cg_list, i);
        if (info == NULL || CFGetTypeID(info) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFNumberRef layer_ref = CFDictionaryGetValue(info, kCGWindowLayer);
        int layer = -1;
        if (layer_ref == NULL ||
            !CFNumberGetValue(layer_ref, kCFNumberIntType, &layer) ||
            layer != 0) {
            continue;
        }
        CFNumberRef pid_ref = CFDictionaryGetValue(info, kCGWindowOwnerPID);
        int owner_pid = 0;
        if (pid_ref == NULL ||
            !CFNumberGetValue(pid_ref, kCFNumberIntType, &owner_pid) ||
            owner_pid <= 0 || (pid_t)owner_pid == self_pid) {
            continue;
        }
        CFDictionaryRef bounds_ref =
            CFDictionaryGetValue(info, kCGWindowBounds);
        CGRect bounds = CGRectZero;
        if (bounds_ref == NULL ||
            CFGetTypeID(bounds_ref) != CFDictionaryGetTypeID() ||
            !CGRectMakeWithDictionaryRepresentation(bounds_ref, &bounds)) {
            continue;
        }
        if (bounds.size.width < 350.0 || bounds.size.height < 250.0) {
            continue;
        }
        CFNumberRef wid_ref = CFDictionaryGetValue(info, kCGWindowNumber);
        int64_t wid64 = 0;
        if (wid_ref == NULL ||
            !CFNumberGetValue(wid_ref, kCFNumberSInt64Type, &wid64) ||
            wid64 <= 0 || wid64 > UINT32_MAX) {
            continue;
        }
        if (n >= capacity) {
            overflow = true;
            break;
        }
        out_ids[n++] = (uint32_t)wid64;
    }
    CFRelease(cg_list);
    if (overflow) {
        return false;
    }
    if (n > 1) {
        qsort(out_ids, n, sizeof(out_ids[0]), cmp_uint32);
    }
    *out_count = n;
    return true;
}

bool ax_list_windows(AxWindowList *list)
{
    if (list == NULL) {
        return false;
    }
    list->windows = NULL;
    list->count = 0;

    CFArrayRef cg_list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll |
                                                        kCGWindowListExcludeDesktopElements,
                                                    kCGNullWindowID);
    if (cg_list == NULL) {
        return false;
    }

    pid_t self_pid = getpid();
    CgWindow *candidates = NULL;
    size_t candidate_count = 0;
    size_t capacity = 0;

    CFIndex cg_count = CFArrayGetCount(cg_list);
    for (CFIndex i = 0; i < cg_count; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(cg_list, i);
        if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef info = (CFDictionaryRef)item;

        int64_t layer = 0;
        if (!dict_get_int64(info, kCGWindowLayer, &layer) || layer != 0) {
            continue;
        }

        CFTypeRef owner = CFDictionaryGetValue(info, kCGWindowOwnerName);
        if (owner != NULL && CFGetTypeID(owner) == CFStringGetTypeID() &&
            CFEqual(owner, CFSTR("Dock"))) {
            continue;
        }

        int64_t pid_value = 0;
        if (!dict_get_int64(info, kCGWindowOwnerPID, &pid_value) ||
            pid_value <= 0 || pid_value > INT32_MAX ||
            (pid_t)pid_value == self_pid) {
            continue;
        }

        int64_t window_number = 0;
        if (!dict_get_int64(info, kCGWindowNumber, &window_number) ||
            window_number <= 0 || window_number > UINT32_MAX) {
            continue;
        }

        CFTypeRef bounds_ref = CFDictionaryGetValue(info, kCGWindowBounds);
        if (bounds_ref == NULL || CFGetTypeID(bounds_ref) != CFDictionaryGetTypeID()) {
            continue;
        }
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)bounds_ref, &bounds)) {
            continue;
        }
        if (bounds.size.width < 350.0 || bounds.size.height < 250.0) {
            continue;
        }

        bool duplicate = false;
        for (size_t j = 0; j < candidate_count; j++) {
            if (candidates[j].window_id == (uint32_t)window_number) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }

        if (candidate_count == capacity) {
            size_t new_capacity = capacity == 0 ? 32 : capacity * 2;
            CgWindow *grown = realloc(candidates, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                break;
            }
            candidates = grown;
            capacity = new_capacity;
        }

        candidates[candidate_count].window_id = (uint32_t)window_number;
        candidates[candidate_count].pid = (pid_t)pid_value;
        candidates[candidate_count].bounds = bounds;
        candidates[candidate_count].used = false;
        candidate_count++;
    }

    for (size_t i = 0; i < candidate_count; i++) {
        pid_t pid = candidates[i].pid;
        bool already_processed = false;
        for (size_t j = 0; j < i; j++) {
            if (candidates[j].pid == pid) {
                already_processed = true;
                break;
            }
        }
        if (!already_processed) {
            collect_windows_for_pid(pid, candidates, candidate_count, list);
        }
    }

    free(candidates);
    CFRelease(cg_list);
    return true;
}

void ax_window_list_destroy(AxWindowList *list)
{
    if (list == NULL) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->windows[i].element != NULL) {
            CFRelease(list->windows[i].element);
        }
    }
    free(list->windows);
    list->windows = NULL;
    list->count = 0;
}

bool ax_collect_all_window_ids(uint32_t *out_ids, size_t max_count, size_t *out_count)
{
    if (out_count != NULL) {
        *out_count = 0;
    }
    if (out_ids == NULL && max_count > 0) {
        return false;
    }

    CFArrayRef cg_list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll |
                                                        kCGWindowListExcludeDesktopElements,
                                                    kCGNullWindowID);
    if (cg_list == NULL) {
        return false;
    }

    size_t written = 0;
    CFIndex cg_count = CFArrayGetCount(cg_list);
    for (CFIndex i = 0; i < cg_count && written < max_count; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(cg_list, i);
        if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef info = (CFDictionaryRef)item;

        int64_t layer = 0;
        if (!dict_get_int64(info, kCGWindowLayer, &layer) || layer != 0) {
            continue;
        }

        int64_t window_number = 0;
        if (!dict_get_int64(info, kCGWindowNumber, &window_number) ||
            window_number <= 0 || window_number > UINT32_MAX) {
            continue;
        }

        out_ids[written] = (uint32_t)window_number;
        written++;
    }

    CFRelease(cg_list);
    if (out_count != NULL) {
        *out_count = written;
    }
    return true;
}

bool ax_move_resize(AXUIElementRef window, CGRect frame)
{
    if (window == NULL) {
        return false;
    }
    if (!(frame.size.width >= 0.0) || !(frame.size.height >= 0.0)) {
        return false;
    }

    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }
    if (ax_pid_is_throttled(pid)) {
        return false;
    }
    ax_set_messaging_timeout(window);

    CFTypeRef position_ref = NULL;
    CFTypeRef size_ref = NULL;
    CGPoint cur_pos = {0.0, 0.0};
    CGSize cur_size = {0.0, 0.0};
    bool have_pos = false;
    bool have_size = false;
    AXError pos_err = kAXErrorSuccess;
    AXError size_err = kAXErrorSuccess;

    uint32_t sl_wid = 0;
    CGRect sl_cur = CGRectZero;
    if (sl_ax_get_window_id(window, &sl_wid) &&
        sl_get_window_bounds(sl_wid, &sl_cur)) {
        cur_pos = sl_cur.origin;
        cur_size = sl_cur.size;
        have_pos = true;
        have_size = true;
    } else {
        pos_err = ax_copy_attribute_pid(window, kAXPositionAttribute,
                                        &position_ref, pid);
        if (pos_err == kAXErrorSuccess &&
            position_ref != NULL && CFGetTypeID(position_ref) == AXValueGetTypeID() &&
            AXValueGetValue((AXValueRef)position_ref, kAXValueCGPointType, &cur_pos)) {
            have_pos = true;
        }
        size_err = ax_copy_attribute_pid(window, kAXSizeAttribute,
                                         &size_ref, pid);
        if (size_err == kAXErrorSuccess &&
            size_ref != NULL && CFGetTypeID(size_ref) == AXValueGetTypeID() &&
            AXValueGetValue((AXValueRef)size_ref, kAXValueCGSizeType, &cur_size)) {
            have_size = true;
        }
    }

    bool need_move = !have_pos ||
                     fabs(cur_pos.x - frame.origin.x) > 2.0 ||
                     fabs(cur_pos.y - frame.origin.y) > 2.0;
    bool need_resize = !have_size ||
                       fabs(cur_size.width - frame.size.width) > 2.0 ||
                       fabs(cur_size.height - frame.size.height) > 2.0;

    if (position_ref != NULL) {
        CFRelease(position_ref);
    }
    if (size_ref != NULL) {
        CFRelease(size_ref);
    }

    if (pos_err == kAXErrorCannotComplete || size_err == kAXErrorCannotComplete) {
        return false;
    }

    if (!need_move && !need_resize) {
        return true;
    }

    bool shrinks_any = have_size &&
                       (frame.size.width < cur_size.width - 2.0 ||
                        frame.size.height < cur_size.height - 2.0);
    bool grows_any = !have_size ||
                     (frame.size.width > cur_size.width + 2.0 ||
                      frame.size.height > cur_size.height + 2.0);

    AXUIElementRef restore_app = NULL;
    ax_eui_disable(pid, &restore_app);

    AXValueRef position_value = NULL;
    AXValueRef size_value = NULL;
    bool ok = true;

    if (need_move) {
        CGPoint position = frame.origin;
        position_value = AXValueCreate(kAXValueCGPointType, &position);
        if (position_value == NULL) {
            ok = false;
        }
    }
    if (need_resize) {
        CGSize size = frame.size;
        size_value = AXValueCreate(kAXValueCGSizeType, &size);
        if (size_value == NULL) {
            ok = false;
        }
    }

    if (ok) {
        if (need_resize && shrinks_any) {
            if (ax_set_attribute_pid(window, kAXSizeAttribute, size_value,
                                     pid) != kAXErrorSuccess) {
                ok = false;
            }
        }
        if (need_move) {
            if (ax_set_attribute_pid(window, kAXPositionAttribute, position_value,
                                     pid) != kAXErrorSuccess) {
                ok = false;
            }
        }
        if (need_resize && (!shrinks_any || (need_move && grows_any))) {
            if (ax_set_attribute_pid(window, kAXSizeAttribute, size_value,
                                     pid) != kAXErrorSuccess) {
                ok = false;
            }
        }
        if (need_move && grows_any && position_value != NULL) {
            CGPoint check_pos = {0.0, 0.0};
            bool have_check = false;
            CGRect sl_after = CGRectZero;
            if (sl_wid != 0 && sl_get_window_bounds(sl_wid, &sl_after)) {
                check_pos = sl_after.origin;
                have_check = true;
            } else {
                CFTypeRef check_ref = NULL;
                have_check =
                    ax_copy_attribute_pid(window, kAXPositionAttribute,
                                          &check_ref, pid) == kAXErrorSuccess &&
                    check_ref != NULL &&
                    CFGetTypeID(check_ref) == AXValueGetTypeID() &&
                    AXValueGetValue((AXValueRef)check_ref, kAXValueCGPointType,
                                    &check_pos);
                if (check_ref != NULL) {
                    CFRelease(check_ref);
                }
            }
            if (!have_check ||
                fabs(check_pos.x - frame.origin.x) > 2.0 ||
                fabs(check_pos.y - frame.origin.y) > 2.0) {
                if (ax_set_attribute_pid(window, kAXPositionAttribute,
                                         position_value, pid) != kAXErrorSuccess) {
                    ok = false;
                }
            }
        }
    }

    ax_restore_eui(pid, restore_app);
    if (position_value != NULL) {
        CFRelease(position_value);
    }
    if (size_value != NULL) {
        CFRelease(size_value);
    }
    return ok;
}

static bool ax_move_only_impl(AXUIElementRef window, double x, double y,
                              bool bypass_throttle)
{
    if (window == NULL || !isfinite(x) || !isfinite(y)) {
        return false;
    }
    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }
    if (!bypass_throttle && ax_pid_is_throttled(pid)) {
        return false;
    }
    ax_set_messaging_timeout(window);

    CFTypeRef position_ref = NULL;
    CGPoint cur_pos = {0.0, 0.0};
    bool have_pos = false;
    AXError pos_err = ax_copy_attribute_pid(window, kAXPositionAttribute,
                                            &position_ref, pid);
    if (pos_err == kAXErrorSuccess &&
        position_ref != NULL && CFGetTypeID(position_ref) == AXValueGetTypeID() &&
        AXValueGetValue((AXValueRef)position_ref, kAXValueCGPointType, &cur_pos)) {
        have_pos = true;
    }
    if (position_ref != NULL) {
        CFRelease(position_ref);
    }
    if (pos_err == kAXErrorCannotComplete) {
        return false;
    }
    if (have_pos && fabs(cur_pos.x - x) <= 2.0 &&
        fabs(cur_pos.y - y) <= 2.0) {
        return true;
    }

    AXUIElementRef restore_app = NULL;
    ax_eui_disable(pid, &restore_app);

    CGPoint position = {x, y};
    AXValueRef position_value = AXValueCreate(kAXValueCGPointType, &position);
    bool ok = position_value != NULL;
    if (ok &&
        ax_set_attribute_pid(window, kAXPositionAttribute, position_value,
                             pid) != kAXErrorSuccess) {
        ok = false;
    }
    ax_restore_eui(pid, restore_app);
    if (position_value != NULL) {
        CFRelease(position_value);
    }
    return ok;
}

bool ax_move_only(AXUIElementRef window, double x, double y)
{
    return ax_move_only_impl(window, x, y, false);
}

bool ax_move_only_bypass_throttle(AXUIElementRef window, double x, double y)
{
    return ax_move_only_impl(window, x, y, true);
}

AxWindowKind ax_classify_window(AXUIElementRef window)
{
    if (window == NULL) {
        return AX_WIN_INVALID;
    }
    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return AX_WIN_INVALID;
    }
    if (ax_pid_is_throttled(pid)) {
        return AX_WIN_INVALID;
    }
    ax_set_messaging_timeout(window);

    CFTypeRef role_ref = NULL;
    AXError err = ax_copy_attribute_pid(window, kAXRoleAttribute, &role_ref, pid);
    bool is_window = err == kAXErrorSuccess &&
                     role_ref != NULL &&
                     CFGetTypeID(role_ref) == CFStringGetTypeID() &&
                     CFEqual(role_ref, kAXWindowRole);
    if (role_ref != NULL) {
        CFRelease(role_ref);
    }
    if (!is_window) {
        return AX_WIN_INVALID;
    }

    CFTypeRef subrole_ref = NULL;
    err = ax_copy_attribute_pid(window, kAXSubroleAttribute, &subrole_ref, pid);
    if (err == kAXErrorCannotComplete) {
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        return AX_WIN_INVALID;
    }
    bool standard = false;
    bool explicit_dialog = false;
    bool deferred_subrole = false;
    if (err == kAXErrorSuccess) {
        bool is_string = subrole_ref != NULL &&
                         CFGetTypeID(subrole_ref) == CFStringGetTypeID();
        if (is_string) {
            CFStringRef subrole = (CFStringRef)subrole_ref;
            standard = CFEqual(subrole, kAXStandardWindowSubrole);
            if (!standard) {
                explicit_dialog =
                    CFEqual(subrole, kAXDialogSubrole) ||
                    CFEqual(subrole, kAXSystemDialogSubrole) ||
                    CFEqual(subrole, kAXFloatingWindowSubrole) ||
                    CFEqual(subrole, kAXSystemFloatingWindowSubrole);
                if (!explicit_dialog) {
                    deferred_subrole = true;
                }
            }
        } else {
            deferred_subrole = true;
        }
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        if (explicit_dialog) {
            return AX_WIN_DIALOG_OR_POPUP;
        }
    } else if (err == kAXErrorAttributeUnsupported || err == kAXErrorNoValue) {
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        deferred_subrole = true;
    } else {
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        return AX_WIN_INVALID;
    }

    Boolean settable = false;
    AXError settable_err = ax_is_attribute_settable_pid(window, kAXSizeAttribute,
                                                        &settable, pid);
    if (settable_err == kAXErrorCannotComplete) {
        return AX_WIN_INVALID;
    }
    if (settable_err == kAXErrorSuccess && !settable) {
        return AX_WIN_NON_RESIZABLE;
    }
    if (standard) {
        return AX_WIN_STANDARD;
    }
    if (deferred_subrole) {
        return AX_WIN_UNKNOWN;
    }
    return AX_WIN_STANDARD;
}

static AxParkConfig ax_effective_park_config(const AxParkConfig *cfg)
{
    AxParkConfig effective = { AX_PARK_BOTTOM_RIGHT, 0 };
    if (cfg != NULL) {
        effective = *cfg;
    }
    if (effective.corner < AX_PARK_BOTTOM_RIGHT ||
        effective.corner > AX_PARK_OUTER_LEFT) {
        effective.corner = AX_PARK_BOTTOM_RIGHT;
    }
    return effective;
}

static ParkGeomCache g_park_cache;

static ParkGeomCorner ax_park_geom_corner(AxParkCorner corner)
{
    switch (corner) {
    case AX_PARK_BOTTOM_LEFT:
        return PARK_GEOM_BOTTOM_LEFT;
    case AX_PARK_OUTER_RIGHT:
        return PARK_GEOM_OUTER_RIGHT;
    case AX_PARK_OUTER_LEFT:
        return PARK_GEOM_OUTER_LEFT;
    case AX_PARK_BOTTOM_RIGHT:
    default:
        return PARK_GEOM_BOTTOM_RIGHT;
    }
}

static ParkRect ax_park_rect_from_cg(CGRect rect)
{
    ParkRect out = {
        rect.origin.x,
        rect.origin.y,
        rect.size.width,
        rect.size.height,
    };
    return out;
}

void ax_invalidate_park_cache(void)
{
    park_geom_cache_invalidate(&g_park_cache);
}

size_t ax_get_active_display_bounds(ParkRect *out, size_t capacity)
{
    if (out == NULL || capacity == 0) {
        return 0;
    }
    CGDirectDisplayID display_ids[AX_PARK_DISPLAY_MAX];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(AX_PARK_DISPLAY_MAX, display_ids, &count) !=
        kCGErrorSuccess) {
        return 0;
    }
    size_t written = 0;
    for (uint32_t i = 0; i < count && written < capacity; i++) {
        out[written++] =
            ax_park_rect_from_cg(CGDisplayBounds(display_ids[i]));
    }
    return written;
}

ParkRect ax_get_main_display_bounds(void)
{
    return ax_park_rect_from_cg(CGDisplayBounds(CGMainDisplayID()));
}

static bool ax_ensure_park_cache(const AxParkConfig *cfg)
{
    AxParkConfig effective = ax_effective_park_config(cfg);
    ParkGeomCorner corner = ax_park_geom_corner(effective.corner);
    if (park_geom_cache_matches(&g_park_cache, corner,
                                effective.display_index)) {
        return true;
    }
    if (g_park_cache.valid) {
        park_geom_cache_invalidate(&g_park_cache);
    }

    CGDirectDisplayID display_ids[AX_PARK_DISPLAY_MAX];
    uint32_t count = 0;
    ParkRect rects[PARK_GEOM_MAX_DISPLAYS];
    size_t rect_count = 0;
    if (CGGetActiveDisplayList(AX_PARK_DISPLAY_MAX, display_ids, &count) ==
        kCGErrorSuccess) {
        if (count > AX_PARK_DISPLAY_MAX) {
            count = AX_PARK_DISPLAY_MAX;
        }
        for (uint32_t i = 0; i < count; i++) {
            rects[rect_count++] =
                ax_park_rect_from_cg(CGDisplayBounds(display_ids[i]));
        }
    }

    ParkRect main_bounds =
        ax_park_rect_from_cg(CGDisplayBounds(CGMainDisplayID()));
    return park_geom_cache_update(&g_park_cache, corner,
                                  effective.display_index, main_bounds,
                                  rects, rect_count,
                                  PARK_GEOM_DEFAULT_EPSILON);
}

bool ax_get_park_point(const AxParkConfig *cfg, double win_w,
                       double *out_x, double *out_y)
{
    if (out_x == NULL || out_y == NULL) {
        return false;
    }
    if (!ax_ensure_park_cache(cfg)) {
        return false;
    }
    return park_geom_cache_get_point(&g_park_cache, win_w, out_x, out_y);
}

bool ax_is_point_in_park_zone(const AxParkConfig *cfg, double x, double y,
                              double tolerance)
{
    if (!ax_ensure_park_cache(cfg)) {
        return false;
    }
    return park_geom_is_point_in_zone(g_park_cache.resolved_corner,
                                      g_park_cache.bounds, x, y, tolerance);
}

bool ax_is_frame_offscreen(const AxParkConfig *cfg, double x, double y,
                           double w, double h, double sliver_px)
{
    if (!ax_ensure_park_cache(cfg)) {
        return false;
    }
    ParkRect frame = {x, y, w, h};
    return park_geom_is_frame_offscreen(&frame, g_park_cache.displays,
                                        g_park_cache.display_count, sliver_px);
}

void ax_park_observe_move(const AxParkConfig *cfg, AXUIElementRef window,
                          double requested_x, double requested_y)
{
    if (window == NULL || !ax_ensure_park_cache(cfg) ||
        g_park_cache.observe_attempted) {
        return;
    }
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    bool frame_valid = ax_get_window_frame(window, &x, &y, &w, &h);
    park_geom_cache_observe(&g_park_cache, requested_x, requested_y,
                            frame_valid, x, y, 2.0);
}

bool ax_focus(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }
    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }
    if (ax_pid_is_throttled(pid)) {
        return false;
    }
    ax_set_messaging_timeout(window);

    bool ok = true;
    AXError main_err = ax_set_attribute_pid(window, kAXMainAttribute,
                                            kCFBooleanTrue, pid);
    if (main_err == kAXErrorCannotComplete) {
        return false;
    }
    if (main_err != kAXErrorSuccess) {
        ok = false;
    }
    if (!workspace_activate_pid(pid)) {
        ok = false;
    }
    AXError raise_err = AXUIElementPerformAction(window, kAXRaiseAction);
    if (raise_err == kAXErrorCannotComplete) {
        ax_pid_record_error(pid, raise_err);
        return false;
    }
    if (raise_err == kAXErrorSuccess) {
        ax_pid_clear_error(pid);
    }
    if (raise_err != kAXErrorSuccess) {
        ok = false;
    }
    return ok;
}

bool ax_close(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }
    ax_set_messaging_timeout(window);

    CFTypeRef close_button_ref = NULL;
    if (ax_copy_attribute(window, kAXCloseButtonAttribute, &close_button_ref) != kAXErrorSuccess ||
        close_button_ref == NULL || CFGetTypeID(close_button_ref) != AXUIElementGetTypeID()) {
        if (close_button_ref != NULL) {
            CFRelease(close_button_ref);
        }
        return false;
    }

    ax_set_messaging_timeout((AXUIElementRef)close_button_ref);
    AXError error = AXUIElementPerformAction((AXUIElementRef)close_button_ref, kAXPressAction);
    CFRelease(close_button_ref);
    return error == kAXErrorSuccess;
}

static void ax_observer_callback(AXObserverRef observer, AXUIElementRef element,
                                 CFStringRef notification, void *refcon)
{
    AxObserverHandle *handle = (AxObserverHandle *)refcon;
    if (handle != NULL && handle->callback != NULL) {
        handle->callback(observer, element, notification, handle->context);
    }
}

AxObserverHandle *ax_observer_create(pid_t pid, AxEventCallback callback, void *context)
{
    if (pid <= 0 || callback == NULL) {
        return NULL;
    }

    AXObserverRef observer = NULL;
    if (AXObserverCreate(pid, ax_observer_callback, &observer) != kAXErrorSuccess ||
        observer == NULL) {
        return NULL;
    }

    AxObserverHandle *handle = calloc(1, sizeof(*handle));
    if (handle == NULL) {
        CFRelease(observer);
        return NULL;
    }
    handle->observer = observer;
    handle->pid = pid;
    handle->callback = callback;
    handle->context = context;

    handle->app = ax_create_application(pid);
    if (handle->app == NULL) {
        CFRelease(observer);
        free(handle);
        return NULL;
    }

    size_t added = 0;
    for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
        AXError error = AXObserverAddNotification(handle->observer, handle->app,
                                                  kAxNotifications[i], handle);
        if (error == kAXErrorSuccess || error == kAXErrorNotificationAlreadyRegistered) {
            added++;
        }
    }

    if (added == 0) {
        CFRelease(handle->app);
        CFRelease(handle->observer);
        free(handle);
        return NULL;
    }

    handle->source = AXObserverGetRunLoopSource(handle->observer);
    if (handle->source == NULL) {
        for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
            (void)AXObserverRemoveNotification(handle->observer, handle->app, kAxNotifications[i]);
        }
        CFRelease(handle->app);
        CFRelease(handle->observer);
        free(handle);
        return NULL;
    }

    CFRunLoopAddSource(CFRunLoopGetMain(), handle->source, kCFRunLoopCommonModes);
    return handle;
}

AXObserverRef ax_observer_get_ref(AxObserverHandle *handle)
{
    return handle != NULL ? handle->observer : NULL;
}

void ax_observer_destroy(AxObserverHandle *handle)
{
    if (handle == NULL) {
        return;
    }

    if (handle->source != NULL) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), handle->source, kCFRunLoopCommonModes);
        handle->source = NULL;
    }
    if (handle->observer != NULL && handle->app != NULL) {
        for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
            (void)AXObserverRemoveNotification(handle->observer, handle->app, kAxNotifications[i]);
        }
    }
    if (handle->app != NULL) {
        CFRelease(handle->app);
    }
    if (handle->observer != NULL) {
        CFRelease(handle->observer);
    }
    free(handle);
}

bool ax_observe_window_destroyed(AXObserverRef observer, AXUIElementRef window, void *refcon)
{
    if (observer == NULL || window == NULL) {
        return false;
    }
    AXError error = AXObserverAddNotification(observer, window,
                                              kAXUIElementDestroyedNotification, refcon);
    return error == kAXErrorSuccess || error == kAXErrorNotificationAlreadyRegistered;
}

void ax_unobserve_window_destroyed(AXObserverRef observer, AXUIElementRef window)
{
    if (observer == NULL || window == NULL) {
        return;
    }
    (void)AXObserverRemoveNotification(observer, window, kAXUIElementDestroyedNotification);
}
