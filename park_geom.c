#include "park_geom.h"

#include <math.h>
#include <string.h>

static double max_d(double a, double b)
{
    return a > b ? a : b;
}

static double min_d(double a, double b)
{
    return a < b ? a : b;
}

static bool rect_valid(ParkRect r)
{
    return r.width > 0.0 && r.height > 0.0;
}

ParkGeomCorner park_geom_normalize_corner(ParkGeomCorner corner)
{
    if (corner < PARK_GEOM_BOTTOM_RIGHT ||
        corner > PARK_GEOM_OUTER_LEFT) {
        return PARK_GEOM_BOTTOM_RIGHT;
    }
    return corner;
}

bool park_geom_is_right_corner(ParkGeomCorner corner)
{
    corner = park_geom_normalize_corner(corner);
    return corner == PARK_GEOM_BOTTOM_RIGHT ||
           corner == PARK_GEOM_OUTER_RIGHT;
}

static bool right_edge_beyond(ParkRect candidate, ParkRect chosen,
                              double epsilon)
{
    double candidate_max_x = candidate.x + candidate.width;
    double chosen_max_x = chosen.x + chosen.width;
    if (candidate_max_x > chosen_max_x + epsilon) {
        return true;
    }
    return fabs(candidate_max_x - chosen_max_x) <= epsilon &&
           candidate.y + candidate.height >
               chosen.y + chosen.height + epsilon;
}

static bool left_edge_beyond(ParkRect candidate, ParkRect chosen,
                             double epsilon)
{
    if (candidate.x < chosen.x - epsilon) {
        return true;
    }
    return fabs(candidate.x - chosen.x) <= epsilon &&
           candidate.y + candidate.height >
               chosen.y + chosen.height + epsilon;
}

static bool any_display_extends_right(const ParkRect *displays, size_t count,
                                      ParkRect chosen, double epsilon)
{
    for (size_t i = 0; i < count; i++) {
        if (right_edge_beyond(displays[i], chosen, epsilon)) {
            return true;
        }
    }
    return false;
}

static bool any_display_extends_left(const ParkRect *displays, size_t count,
                                     ParkRect chosen, double epsilon)
{
    for (size_t i = 0; i < count; i++) {
        if (left_edge_beyond(displays[i], chosen, epsilon)) {
            return true;
        }
    }
    return false;
}

static bool resolve_extreme_right(const ParkRect *displays, size_t count,
                                  double epsilon, ParkRect *out_bounds)
{
    if (displays == NULL || count == 0) {
        return false;
    }
    ParkRect best = displays[0];
    for (size_t i = 1; i < count; i++) {
        ParkRect candidate = displays[i];
        double candidate_max_x = candidate.x + candidate.width;
        double best_max_x = best.x + best.width;
        if (candidate_max_x > best_max_x + epsilon) {
            best = candidate;
        } else if (fabs(candidate_max_x - best_max_x) <= epsilon &&
                   candidate.y + candidate.height >
                       best.y + best.height + epsilon) {
            best = candidate;
        }
    }
    *out_bounds = best;
    return true;
}

static bool resolve_extreme_left(const ParkRect *displays, size_t count,
                                 double epsilon, ParkRect *out_bounds)
{
    if (displays == NULL || count == 0) {
        return false;
    }
    ParkRect best = displays[0];
    for (size_t i = 1; i < count; i++) {
        ParkRect candidate = displays[i];
        if (candidate.x < best.x - epsilon) {
            best = candidate;
        } else if (fabs(candidate.x - best.x) <= epsilon &&
                   candidate.y + candidate.height >
                       best.y + best.height + epsilon) {
            best = candidate;
        }
    }
    *out_bounds = best;
    return true;
}

bool park_geom_resolve(ParkGeomCorner corner, int display_index,
                       ParkRect main_bounds, const ParkRect *displays,
                       size_t count, double epsilon,
                       ParkGeomResolution *out_resolution)
{
    if (out_resolution == NULL) {
        return false;
    }
    if (epsilon < 0.0) {
        epsilon = 0.0;
    }
    corner = park_geom_normalize_corner(corner);
    ParkRect chosen = main_bounds;
    if (display_index >= 1 && displays != NULL &&
        (size_t)(display_index - 1) < count) {
        chosen = displays[display_index - 1];
    }

    bool right = park_geom_is_right_corner(corner);
    bool unsafe = false;
    if (displays != NULL && count > 0) {
        unsafe = right
                     ? any_display_extends_right(displays, count, chosen,
                                                 epsilon)
                     : any_display_extends_left(displays, count, chosen,
                                                epsilon);
    }

    if (!unsafe) {
        out_resolution->corner = corner;
        out_resolution->bounds = chosen;
        return true;
    }

    ParkRect extreme;
    if (right) {
        if (resolve_extreme_right(displays, count, epsilon, &extreme)) {
            out_resolution->corner = PARK_GEOM_OUTER_RIGHT;
            out_resolution->bounds = extreme;
            return true;
        }
        out_resolution->corner = PARK_GEOM_OUTER_RIGHT;
        out_resolution->bounds = main_bounds;
        return true;
    }
    if (resolve_extreme_left(displays, count, epsilon, &extreme)) {
        out_resolution->corner = PARK_GEOM_OUTER_LEFT;
        out_resolution->bounds = extreme;
        return true;
    }
    out_resolution->corner = PARK_GEOM_OUTER_LEFT;
    out_resolution->bounds = main_bounds;
    return true;
}

bool park_geom_park_point(ParkGeomCorner corner, ParkRect bounds, double win_w,
                          double *out_x, double *out_y)
{
    if (out_x == NULL || out_y == NULL) {
        return false;
    }
    corner = park_geom_normalize_corner(corner);
    if (park_geom_is_right_corner(corner)) {
        *out_x = bounds.x + bounds.width - 1.0;
    } else {
        double safe_w = win_w > 1.0 ? win_w : bounds.width;
        if (safe_w < 1.0) {
            safe_w = 1.0;
        }
        *out_x = bounds.x - (safe_w - 1.0);
    }
    *out_y = bounds.y + bounds.height - 1.0;
    return true;
}

bool park_geom_is_point_in_zone(ParkGeomCorner corner, ParkRect bounds,
                                double x, double y, double tolerance)
{
    corner = park_geom_normalize_corner(corner);
    double py = bounds.y + bounds.height - 1.0;
    if (park_geom_is_right_corner(corner)) {
        double px = bounds.x + bounds.width - 1.0;
        return fabs(x - px) <= tolerance &&
               fabs(y - py) <= tolerance;
    }
    return x <= bounds.x - 1.0 && fabs(y - py) <= tolerance;
}

static double overlap_extent(ParkRect frame, ParkRect display,
                             double *out_overlap_w, double *out_overlap_h)
{
    double left = max_d(frame.x, display.x);
    double right = min_d(frame.x + frame.width,
                         display.x + display.width);
    double top = max_d(frame.y, display.y);
    double bottom = min_d(frame.y + frame.height,
                          display.y + display.height);
    double ow = right - left;
    double oh = bottom - top;
    if (ow <= 0.0 || oh <= 0.0) {
        if (out_overlap_w != NULL) {
            *out_overlap_w = 0.0;
        }
        if (out_overlap_h != NULL) {
            *out_overlap_h = 0.0;
        }
        return 0.0;
    }
    if (out_overlap_w != NULL) {
        *out_overlap_w = ow;
    }
    if (out_overlap_h != NULL) {
        *out_overlap_h = oh;
    }
    return min_d(ow, oh);
}

double park_geom_max_overlap_extent(const ParkRect *frame,
                                    const ParkRect *displays, size_t count)
{
    if (frame == NULL || displays == NULL || !rect_valid(*frame)) {
        return 0.0;
    }
    double max_extent = 0.0;
    for (size_t i = 0; i < count; i++) {
        double extent = overlap_extent(*frame, displays[i], NULL, NULL);
        if (extent > max_extent) {
            max_extent = extent;
        }
    }
    return max_extent;
}

double park_geom_visible_area(const ParkRect *frame, const ParkRect *displays,
                              size_t count)
{
    if (frame == NULL || displays == NULL || !rect_valid(*frame)) {
        return 0.0;
    }
    double total = 0.0;
    for (size_t i = 0; i < count; i++) {
        double ow = 0.0;
        double oh = 0.0;
        (void)overlap_extent(*frame, displays[i], &ow, &oh);
        total += ow * oh;
    }
    return total;
}

bool park_geom_is_frame_offscreen(const ParkRect *frame,
                                  const ParkRect *displays, size_t count,
                                  double sliver_px)
{
    if (frame == NULL || displays == NULL || count == 0 ||
        !rect_valid(*frame)) {
        return false;
    }
    if (sliver_px < 0.0) {
        sliver_px = 0.0;
    }
    return park_geom_max_overlap_extent(frame, displays, count) <=
           sliver_px;
}

void park_geom_cache_init(ParkGeomCache *cache)
{
    if (cache == NULL) {
        return;
    }
    memset(cache, 0, sizeof(*cache));
}

void park_geom_cache_invalidate(ParkGeomCache *cache)
{
    if (cache == NULL) {
        return;
    }
    cache->generation++;
    cache->valid = false;
    cache->display_count = 0;
    cache->observe_attempted = false;
    cache->has_clamped = false;
    cache->clamped_x = 0.0;
    cache->clamped_y = 0.0;
    cache->clamped_dx = 0.0;
    cache->clamped_dy = 0.0;
}

bool park_geom_cache_matches(const ParkGeomCache *cache,
                             ParkGeomCorner corner, int display_index)
{
    if (cache == NULL || !cache->valid) {
        return false;
    }
    if (display_index < 0) {
        display_index = 0;
    }
    return cache->cfg_corner == park_geom_normalize_corner(corner) &&
           cache->cfg_display_index == display_index;
}

bool park_geom_cache_update(ParkGeomCache *cache, ParkGeomCorner corner,
                            int display_index, ParkRect main_bounds,
                            const ParkRect *displays, size_t count,
                            double epsilon)
{
    if (cache == NULL) {
        return false;
    }
    corner = park_geom_normalize_corner(corner);
    if (display_index < 0) {
        display_index = 0;
    }
    ParkGeomResolution resolution;
    if (!park_geom_resolve(corner, display_index, main_bounds, displays,
                           count, epsilon, &resolution)) {
        return false;
    }
    cache->cfg_corner = corner;
    cache->cfg_display_index = display_index;
    cache->display_count = 0;
    if (displays != NULL) {
        size_t copy_count = count;
        if (copy_count > PARK_GEOM_MAX_DISPLAYS) {
            copy_count = PARK_GEOM_MAX_DISPLAYS;
        }
        for (size_t i = 0; i < copy_count; i++) {
            cache->displays[i] = displays[i];
        }
        cache->display_count = copy_count;
    }
    cache->resolved_corner = resolution.corner;
    cache->bounds = resolution.bounds;
    cache->ref_x = park_geom_is_right_corner(resolution.corner)
                       ? resolution.bounds.x + resolution.bounds.width - 1.0
                       : resolution.bounds.x;
    cache->ref_y = resolution.bounds.y + resolution.bounds.height - 1.0;
    cache->observe_attempted = false;
    cache->has_clamped = false;
    cache->clamped_x = 0.0;
    cache->clamped_y = 0.0;
    cache->clamped_dx = 0.0;
    cache->clamped_dy = 0.0;
    cache->valid = true;
    return true;
}

bool park_geom_cache_get_point(const ParkGeomCache *cache, double win_w,
                               double *out_x, double *out_y)
{
    if (cache == NULL || !cache->valid) {
        return false;
    }
    return park_geom_park_point(cache->resolved_corner, cache->bounds,
                                win_w, out_x, out_y);
}

void park_geom_cache_observe(ParkGeomCache *cache, double requested_x,
                             double requested_y, bool frame_valid,
                             double actual_x, double actual_y,
                             double tolerance)
{
    if (cache == NULL || !cache->valid || cache->observe_attempted) {
        return;
    }
    if (tolerance < 0.0) {
        tolerance = 0.0;
    }
    cache->observe_attempted = true;
    if (!frame_valid) {
        return;
    }
    double dx = actual_x - requested_x;
    double dy = actual_y - requested_y;
    if (fabs(dx) > tolerance || fabs(dy) > tolerance) {
        cache->has_clamped = true;
        cache->clamped_x = actual_x;
        cache->clamped_y = actual_y;
        cache->clamped_dx = dx;
        cache->clamped_dy = dy;
    }
}
