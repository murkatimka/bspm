#ifndef BSPM_PARKED_LEDGER_H
#define BSPM_PARKED_LEDGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "park_geom.h"

#define PARKED_LEDGER_MAX 1024
#define PARKED_LEDGER_VERSION 1
#define PARKED_LEDGER_SLIVER_PX 8.0

typedef struct {
    uint32_t window_id;
    pid_t pid;
    uint64_t proc_start_sec;
    uint64_t proc_start_usec;
    char app_id[128];
    double x;
    double y;
    double width;
    double height;
} ParkedEntry;

typedef struct {
    ParkedEntry entries[PARKED_LEDGER_MAX];
    size_t count;
} ParkedLedger;

void parked_ledger_init(ParkedLedger *ledger);
bool parked_ledger_upsert(ParkedLedger *ledger, const ParkedEntry *entry);
bool parked_ledger_remove(ParkedLedger *ledger, uint32_t window_id);
ParkedEntry *parked_ledger_find(ParkedLedger *ledger, uint32_t window_id);
const ParkedEntry *parked_ledger_find_const(const ParkedLedger *ledger,
                                            uint32_t window_id);

void parked_sanitize_app_id(const char *src, char *dst, size_t cap);
bool parked_ledger_serialize(const ParkedLedger *ledger, char *out,
                             size_t cap, size_t *out_len);
bool parked_ledger_parse(ParkedLedger *ledger, const char *text, size_t len);

bool parked_clamp_restore_point(ParkRect saved, ParkRect current_size,
                                const ParkRect *displays, size_t display_count,
                                ParkRect fallback_visible,
                                double *out_x, double *out_y);

bool parked_ledger_save(const ParkedLedger *ledger);
bool parked_ledger_load(ParkedLedger *ledger);

#endif /* BSPM_PARKED_LEDGER_H */
