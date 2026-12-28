#include "skylight.h"

#include <dlfcn.h>
#include <pthread.h>
#include <string.h>

typedef int (*sls_main_cid_fn)(void);
typedef CGError (*sls_get_bounds_fn)(int cid, uint32_t wid, CGRect *out_frame);
typedef CGError (*sls_window_ordered_fn)(int cid, uint32_t wid, uint8_t *out_ordered);
typedef AXError (*ax_get_window_fn)(AXUIElementRef element, CGWindowID *out_wid);

static pthread_once_t g_sl_once = PTHREAD_ONCE_INIT;
static int g_sl_cid = 0;
static sls_get_bounds_fn g_sl_get_bounds = NULL;
static sls_window_ordered_fn g_sl_is_ordered = NULL;
static ax_get_window_fn g_ax_get_window = NULL;

static void sl_init_once(void)
{
    void *sl = dlopen(
        "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
        RTLD_LAZY | RTLD_LOCAL);
    if (sl != NULL) {
        sls_main_cid_fn main_cid = NULL;
        void *sym_cid = dlsym(sl, "SLSMainConnectionID");
        if (sym_cid != NULL) {
            memcpy(&main_cid, &sym_cid, sizeof(main_cid));
            g_sl_cid = main_cid();
        }
        void *sym_bounds = dlsym(sl, "SLSGetWindowBounds");
        if (sym_bounds != NULL) {
            memcpy(&g_sl_get_bounds, &sym_bounds, sizeof(g_sl_get_bounds));
        }
        void *sym_ordered = dlsym(sl, "SLSWindowIsOrderedIn");
        if (sym_ordered != NULL) {
            memcpy(&g_sl_is_ordered, &sym_ordered, sizeof(g_sl_is_ordered));
        }
    }

    void *ax = dlopen(
        "/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
        RTLD_LAZY | RTLD_LOCAL);
    if (ax != NULL) {
        void *sym_ax_wid = dlsym(ax, "_AXUIElementGetWindow");
        if (sym_ax_wid != NULL) {
            memcpy(&g_ax_get_window, &sym_ax_wid, sizeof(g_ax_get_window));
        }
    }
}

bool sl_available(void)
{
    pthread_once(&g_sl_once, sl_init_once);
    return g_sl_cid != 0 && g_sl_get_bounds != NULL && g_ax_get_window != NULL;
}

bool sl_ax_get_window_id(AXUIElementRef element, uint32_t *out_wid)
{
    if (element == NULL || out_wid == NULL) {
        return false;
    }
    pthread_once(&g_sl_once, sl_init_once);
    if (g_ax_get_window == NULL) {
        return false;
    }
    CGWindowID wid = 0;
    if (g_ax_get_window(element, &wid) != kAXErrorSuccess || wid == 0) {
        return false;
    }
    *out_wid = (uint32_t)wid;
    return true;
}

bool sl_get_window_bounds(uint32_t wid, CGRect *out_frame)
{
    if (wid == 0 || out_frame == NULL) {
        return false;
    }
    pthread_once(&g_sl_once, sl_init_once);
    if (g_sl_cid == 0 || g_sl_get_bounds == NULL) {
        return false;
    }
    CGRect rect = CGRectZero;
    if (g_sl_get_bounds(g_sl_cid, wid, &rect) != kCGErrorSuccess) {
        return false;
    }
    if (!(rect.size.width > 0.0) || !(rect.size.height > 0.0)) {
        return false;
    }
    *out_frame = rect;
    return true;
}

bool sl_window_is_ordered_in(uint32_t wid, bool *out_ordered)
{
    if (wid == 0 || out_ordered == NULL) {
        return false;
    }
    pthread_once(&g_sl_once, sl_init_once);
    if (g_sl_cid == 0 || g_sl_is_ordered == NULL) {
        return false;
    }
    uint8_t ordered = 0;
    if (g_sl_is_ordered(g_sl_cid, wid, &ordered) != kCGErrorSuccess) {
        return false;
    }
    *out_ordered = ordered != 0;
    return true;
}
