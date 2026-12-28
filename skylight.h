#ifndef BSPM_SKYLIGHT_H
#define BSPM_SKYLIGHT_H

#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#include <stdbool.h>
#include <stdint.h>

bool sl_available(void);
bool sl_ax_get_window_id(AXUIElementRef element, uint32_t *out_wid);
bool sl_get_window_bounds(uint32_t wid, CGRect *out_frame);
bool sl_window_is_ordered_in(uint32_t wid, bool *out_ordered);

#endif /* BSPM_SKYLIGHT_H */
