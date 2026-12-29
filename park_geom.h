#ifndef BSPM_PARK_GEOM_H
#define BSPM_PARK_GEOM_H

#include <stdbool.h>
#include <stddef.h>

#define PARK_GEOM_MAX_DISPLAYS 16
#define PARK_GEOM_DEFAULT_EPSILON 0.5

typedef struct {
    double x;
    double y;
    double width;
    double height;
} ParkRect;

typedef enum {
    PARK_GEOM_BOTTOM_RIGHT = 0,
    PARK_GEOM_BOTTOM_LEFT,
    PARK_GEOM_OUTER_RIGHT,
    PARK_GEOM_OUTER_LEFT
} ParkGeomCorner;

typedef struct {
    ParkGeomCorner corner;
    ParkRect bounds;
} ParkGeomResolution;

typedef struct {
    bool valid;
    unsigned long generation;
    ParkGeomCorner cfg_corner;
    int cfg_display_index;
    ParkRect displays[PARK_GEOM_MAX_DISPLAYS];
    size_t display_count;
    ParkGeomCorner resolved_corner;
    ParkRect bounds;
    double ref_x;
    double ref_y;
    bool observe_attempted;
    bool has_clamped;
    double clamped_x;
    double clamped_y;
    double clamped_dx;
    double clamped_dy;
} ParkGeomCache;

ParkGeomCorner park_geom_normalize_corner(ParkGeomCorner corner);
bool park_geom_is_right_corner(ParkGeomCorner corner);

/*
 * Resolve the configured corner/display against the active display list.
 * The configured display is kept when no other display extends beyond its
 * chosen outer edge; otherwise the matching outer extreme display is chosen,
 * with the lower display (greater y + height) winning equal-edge ties.
 */
bool park_geom_resolve(ParkGeomCorner corner, int display_index,
                       ParkRect main_bounds, const ParkRect *displays,
                       size_t count, double epsilon,
                       ParkGeomResolution *out_resolution);

bool park_geom_park_point(ParkGeomCorner corner, ParkRect bounds, double win_w,
                          double *out_x, double *out_y);

bool park_geom_is_point_in_zone(ParkGeomCorner corner, ParkRect bounds,
                                double x, double y, double tolerance);

/*
 * Frame-based off-screen predicate across every active display. Degenerate
 * frames return false. A frame is off-screen only when every display's
 * intersection is empty or a thin sliver (min overlap <= sliver_px).
 */
bool park_geom_is_frame_offscreen(const ParkRect *frame,
                                  const ParkRect *displays, size_t count,
                                  double sliver_px);
double park_geom_visible_area(const ParkRect *frame, const ParkRect *displays,
                              size_t count);
double park_geom_max_overlap_extent(const ParkRect *frame,
                                    const ParkRect *displays, size_t count);

void park_geom_cache_init(ParkGeomCache *cache);
void park_geom_cache_invalidate(ParkGeomCache *cache);
bool park_geom_cache_matches(const ParkGeomCache *cache,
                             ParkGeomCorner corner, int display_index);
bool park_geom_cache_update(ParkGeomCache *cache, ParkGeomCorner corner,
                            int display_index, ParkRect main_bounds,
                            const ParkRect *displays, size_t count,
                            double epsilon);
bool park_geom_cache_get_point(const ParkGeomCache *cache, double win_w,
                               double *out_x, double *out_y);
void park_geom_cache_observe(ParkGeomCache *cache, double requested_x,
                             double requested_y, bool frame_valid,
                             double actual_x, double actual_y,
                             double tolerance);

#endif /* BSPM_PARK_GEOM_H */
