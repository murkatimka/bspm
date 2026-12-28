#ifndef BSPM_WORKSPACE_H
#define BSPM_WORKSPACE_H

#include <stdbool.h>
#include <sys/types.h>

typedef struct {
    void (*on_app_launch)(pid_t pid, void *ctx);
    void (*on_app_activate)(pid_t pid, void *ctx);
    void (*on_app_hide)(pid_t pid, void *ctx);
    void (*on_app_unhide)(pid_t pid, void *ctx);
    void (*on_app_terminate)(pid_t pid, void *ctx);
    void (*on_sleep)(void *ctx);
    void (*on_wake)(void *ctx);
    void (*on_screen_lock)(void *ctx);
    void (*on_screen_unlock)(void *ctx);
    void (*on_screen_params_change)(void *ctx);
} WorkspaceCallbacks;

void workspace_observer_start(const WorkspaceCallbacks *callbacks, void *ctx);
bool workspace_activate_pid(pid_t pid);
void workspace_observer_stop(void);
bool workspace_get_main_screen_insets(double *out_top, double *out_left,
                                      double *out_bottom, double *out_right);

#endif /* BSPM_WORKSPACE_H */
