#include "park_geom.h"

#include <stdio.h>

static int failures = 0;
static int checks = 0;

static double abs_d(double value)
{
    return value < 0.0 ? -value : value;
}

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(actual, expected)                                           \
    do {                                                                       \
        double a_ = (actual);                                                  \
        double e_ = (expected);                                                \
        checks++;                                                              \
        if (abs_d(a_ - e_) > 1e-6) {                                           \
            fprintf(stderr, "FAIL %s:%d: %s = %.6f, expected %.6f\n",          \
                    __FILE__, __LINE__, #actual, a_, e_);                      \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static ParkRect rect(double x, double y, double width, double height)
{
    ParkRect r = {x, y, width, height};
    return r;
}

static void check_rect(ParkRect actual, ParkRect expected)
{
    CHECK_NEAR(actual.x, expected.x);
    CHECK_NEAR(actual.y, expected.y);
    CHECK_NEAR(actual.width, expected.width);
    CHECK_NEAR(actual.height, expected.height);
}

static void test_single_display_park_points(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect displays[] = {main};
    ParkGeomResolution res;
    double px = 0.0;
    double py = 0.0;

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, displays, 1,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, 1439.0);
    CHECK_NEAR(py, 899.0);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, displays, 1,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, -399.0);
    CHECK_NEAR(py, 899.0);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_RIGHT, 0, main, displays, 1,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, 1439.0);
    CHECK_NEAR(py, 899.0);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_LEFT, 0, main, displays, 1,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, -399.0);
    CHECK_NEAR(py, 899.0);

    CHECK(!park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, displays, 1,
                             PARK_GEOM_DEFAULT_EPSILON, NULL));
}

static void test_display_to_right_resolves_outer_right(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect right = rect(1440.0, 0.0, 1920.0, 1080.0);
    ParkRect displays[] = {main, right};
    ParkGeomResolution res;
    double px = 0.0;
    double py = 0.0;

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, right);
    CHECK(park_geom_park_point(res.corner, res.bounds, 500.0, &px, &py));
    CHECK_NEAR(px, 3359.0);
    CHECK_NEAR(py, 1079.0);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_RIGHT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, right);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 1, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, right);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 2, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, right);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, -399.0);
    CHECK_NEAR(py, 899.0);
}

static void test_display_to_left_negative_resolves_outer_left(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect left = rect(-1920.0, 0.0, 1920.0, 1080.0);
    ParkRect displays[] = {main, left};
    ParkGeomResolution res;
    double px = 0.0;
    double py = 0.0;

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, left);
    CHECK(park_geom_park_point(res.corner, res.bounds, 500.0, &px, &py));
    CHECK_NEAR(px, -2419.0);
    CHECK_NEAR(py, 1079.0);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_LEFT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, left);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, main);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 2, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, left);
}

static void test_stacked_equal_edges_tie_break_lower(void)
{
    ParkRect top = rect(0.0, 0.0, 1000.0, 800.0);
    ParkRect bottom = rect(0.0, 800.0, 1000.0, 900.0);
    ParkRect displays[] = {top, bottom};
    ParkGeomResolution res;

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 1, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, bottom);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 1, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, bottom);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 2, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, bottom);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 2, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, bottom);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_RIGHT, 0, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, bottom);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_LEFT, 0, top, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, bottom);
}

static void test_l_shaped_topologies(void)
{
    ParkGeomResolution res;

    ParkRect main = rect(0.0, 0.0, 1920.0, 1080.0);
    ParkRect narrow_below = rect(0.0, 1080.0, 1280.0, 1024.0);
    ParkRect narrow_displays[] = {main, narrow_below};
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, narrow_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, main);
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, narrow_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, narrow_below);

    ParkRect wider_below = rect(0.0, 1080.0, 2560.0, 1024.0);
    ParkRect wider_displays[] = {main, wider_below};
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, wider_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, wider_below);
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, wider_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, wider_below);

    ParkRect offset_right = rect(1920.0, -400.0, 1280.0, 720.0);
    ParkRect offset_displays[] = {main, offset_right};
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, offset_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, offset_right);
    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 0, main, offset_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, main);
    CHECK(park_geom_resolve(PARK_GEOM_OUTER_RIGHT, 0, main, offset_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, offset_right);
    CHECK(park_geom_resolve(PARK_GEOM_OUTER_LEFT, 0, main, offset_displays,
                            2, PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, main);
}

static void test_out_of_range_and_empty_fallback(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect right = rect(1440.0, 0.0, 1440.0, 900.0);
    ParkRect displays[] = {main, right};
    ParkGeomResolution res;
    double px = 0.0;
    double py = 0.0;

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_LEFT, 99, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(res.bounds, main);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, -3, main, displays, 2,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_RIGHT);
    check_rect(res.bounds, right);

    CHECK(park_geom_resolve(PARK_GEOM_BOTTOM_RIGHT, 0, main, NULL, 0,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_BOTTOM_RIGHT);
    check_rect(res.bounds, main);

    CHECK(park_geom_resolve(PARK_GEOM_OUTER_LEFT, 3, main, displays, 0,
                            PARK_GEOM_DEFAULT_EPSILON, &res));
    CHECK(res.corner == PARK_GEOM_OUTER_LEFT);
    check_rect(res.bounds, main);
    CHECK(park_geom_park_point(res.corner, res.bounds, 400.0, &px, &py));
    CHECK_NEAR(px, -399.0);
    CHECK_NEAR(py, 899.0);
}

static void test_left_corner_zero_width_fallback(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    double px = 0.0;
    double py = 0.0;

    CHECK(park_geom_park_point(PARK_GEOM_BOTTOM_LEFT, main, 0.0, &px, &py));
    CHECK_NEAR(px, -1439.0);
    CHECK_NEAR(py, 899.0);
    CHECK(px < main.x);

    CHECK(park_geom_park_point(PARK_GEOM_OUTER_LEFT, main, 1.0, &px, &py));
    CHECK_NEAR(px, -1439.0);
    CHECK_NEAR(py, 899.0);

    CHECK(park_geom_park_point(PARK_GEOM_BOTTOM_LEFT, main, 0.5, &px, &py));
    CHECK_NEAR(px, -1439.0);
    CHECK_NEAR(py, 899.0);

    CHECK(park_geom_park_point(PARK_GEOM_BOTTOM_LEFT, main, 2.0, &px, &py));
    CHECK_NEAR(px, -1.0);
    CHECK_NEAR(py, 899.0);

    ParkRect left = rect(-1920.0, 0.0, 1920.0, 1080.0);
    CHECK(park_geom_park_point(PARK_GEOM_OUTER_LEFT, left, 0.0, &px, &py));
    CHECK_NEAR(px, -3839.0);
    CHECK_NEAR(py, 1079.0);
}

static void test_frame_offscreen_predicate(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect one[] = {main};
    double sliver = 8.0;

    ParkRect fully_left = rect(-300.0, 100.0, 200.0, 200.0);
    CHECK(park_geom_is_frame_offscreen(&fully_left, one, 1, sliver));
    ParkRect fully_right = rect(1500.0, 100.0, 200.0, 200.0);
    CHECK(park_geom_is_frame_offscreen(&fully_right, one, 1, sliver));
    ParkRect fully_below = rect(100.0, 1000.0, 300.0, 200.0);
    CHECK(park_geom_is_frame_offscreen(&fully_below, one, 1, sliver));

    ParkRect corner_sliver = rect(1439.0, 899.0, 400.0, 300.0);
    CHECK(park_geom_is_frame_offscreen(&corner_sliver, one, 1, sliver));
    ParkRect edge_sliver = rect(1439.0, 100.0, 400.0, 300.0);
    CHECK(park_geom_is_frame_offscreen(&edge_sliver, one, 1, sliver));

    ParkRect clamped_inward = rect(1415.0, 875.0, 400.0, 300.0);
    CHECK(!park_geom_is_frame_offscreen(&clamped_inward, one, 1, sliver));

    ParkRect wide = rect(0.0, 0.0, 1920.0, 1080.0);
    ParkRect wide_displays[] = {wide};
    ParkRect clamped_span = rect(0.0, 899.0, 1920.0, 300.0);
    CHECK(!park_geom_is_frame_offscreen(&clamped_span, wide_displays, 1,
                                        sliver));

    ParkRect right_taller = rect(1440.0, 0.0, 1440.0, 1080.0);
    ParkRect multi[] = {main, right_taller};
    ParkRect parked_on_main_edge = rect(1439.0, 899.0, 600.0, 400.0);
    CHECK(!park_geom_is_frame_offscreen(&parked_on_main_edge, multi, 2,
                                        sliver));
    CHECK_NEAR(park_geom_max_overlap_extent(&parked_on_main_edge, multi, 2),
               181.0);

    ParkRect d1 = rect(0.0, 0.0, 1000.0, 900.0);
    ParkRect d2 = rect(1000.0, 0.0, 1000.0, 900.0);
    ParkRect side_by_side[] = {d1, d2};
    ParkRect straddle = rect(999.0, 200.0, 300.0, 300.0);
    CHECK(!park_geom_is_frame_offscreen(&straddle, side_by_side, 2, sliver));

    ParkRect right_display = rect(1440.0, 0.0, 1920.0, 1080.0);
    ParkRect right_multi[] = {main, right_display};
    ParkRect resolved_park = rect(3359.0, 1079.0, 500.0, 400.0);
    CHECK(park_geom_is_frame_offscreen(&resolved_park, right_multi, 2,
                                       sliver));

    ParkRect zero_w = rect(100.0, 100.0, 0.0, 100.0);
    ParkRect zero_h = rect(100.0, 100.0, 100.0, 0.0);
    ParkRect neg_w = rect(100.0, 100.0, -20.0, 100.0);
    CHECK(!park_geom_is_frame_offscreen(&zero_w, one, 1, sliver));
    CHECK(!park_geom_is_frame_offscreen(&zero_h, one, 1, sliver));
    CHECK(!park_geom_is_frame_offscreen(&neg_w, one, 1, sliver));
    CHECK(!park_geom_is_frame_offscreen(NULL, one, 1, sliver));
    CHECK(!park_geom_is_frame_offscreen(&fully_left, NULL, 1, sliver));
    CHECK(!park_geom_is_frame_offscreen(&fully_left, one, 0, sliver));
}

static void test_area_and_point_helpers(void)
{
    ParkRect main = rect(0.0, 0.0, 1000.0, 1000.0);
    ParkRect displays[] = {main};
    ParkRect inside = rect(100.0, 100.0, 300.0, 300.0);
    CHECK_NEAR(park_geom_visible_area(&inside, displays, 1), 90000.0);
    CHECK_NEAR(park_geom_max_overlap_extent(&inside, displays, 1), 300.0);

    ParkRect partial = rect(900.0, 100.0, 300.0, 300.0);
    CHECK_NEAR(park_geom_visible_area(&partial, displays, 1), 30000.0);
    CHECK_NEAR(park_geom_max_overlap_extent(&partial, displays, 1), 100.0);

    ParkRect offscreen = rect(-300.0, -300.0, 100.0, 100.0);
    CHECK_NEAR(park_geom_visible_area(&offscreen, displays, 1), 0.0);

    ParkRect bounds = rect(0.0, 0.0, 1440.0, 900.0);
    CHECK(!park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_LEFT, bounds, 0.0,
                                      899.0, 8.0));
    CHECK(park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_LEFT, bounds, -1.0,
                                     899.0, 8.0));
    CHECK(park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_LEFT, bounds, -399.0,
                                     899.0, 8.0));
    CHECK(!park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_LEFT, bounds, -399.0,
                                      100.0, 8.0));
    CHECK(park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_RIGHT, bounds, 1439.0,
                                     899.0, 8.0));
    CHECK(!park_geom_is_point_in_zone(PARK_GEOM_BOTTOM_RIGHT, bounds, 1415.0,
                                      899.0, 8.0));
}

static void test_cache_invalidation_and_clamped_observation(void)
{
    ParkRect main = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect right = rect(1440.0, 0.0, 1920.0, 1080.0);
    ParkRect displays[] = {main, right};
    ParkGeomCache cache;

    park_geom_cache_init(&cache);
    CHECK(!cache.valid);
    CHECK(cache.generation == 0);
    CHECK(!park_geom_cache_matches(&cache, PARK_GEOM_BOTTOM_RIGHT, 0));
    CHECK(!park_geom_cache_get_point(&cache, 500.0, NULL, NULL));

    CHECK(park_geom_cache_update(&cache, PARK_GEOM_BOTTOM_RIGHT, 0, main,
                                 displays, 2,
                                 PARK_GEOM_DEFAULT_EPSILON));
    CHECK(cache.valid);
    CHECK(cache.display_count == 2);
    CHECK_NEAR(cache.displays[1].x, 1440.0);
    CHECK(cache.resolved_corner == PARK_GEOM_OUTER_RIGHT);
    CHECK_NEAR(cache.ref_x, 3359.0);
    CHECK_NEAR(cache.ref_y, 1079.0);
    CHECK(park_geom_cache_matches(&cache, PARK_GEOM_BOTTOM_RIGHT, 0));
    CHECK(!park_geom_cache_matches(&cache, PARK_GEOM_BOTTOM_LEFT, 0));
    CHECK(!park_geom_cache_matches(&cache, PARK_GEOM_BOTTOM_RIGHT, 1));

    double px = 0.0;
    double py = 0.0;
    CHECK(park_geom_cache_get_point(&cache, 500.0, &px, &py));
    CHECK_NEAR(px, 3359.0);
    CHECK_NEAR(py, 1079.0);

    park_geom_cache_observe(&cache, 3359.0, 1079.0, true, 3334.0, 1054.0,
                            2.0);
    CHECK(cache.observe_attempted);
    CHECK(cache.has_clamped);
    CHECK_NEAR(cache.clamped_x, 3334.0);
    CHECK_NEAR(cache.clamped_y, 1054.0);
    CHECK_NEAR(cache.clamped_dx, -25.0);
    CHECK_NEAR(cache.clamped_dy, -25.0);

    park_geom_cache_observe(&cache, 3359.0, 1079.0, true, 3359.0, 1079.0,
                            2.0);
    CHECK(cache.has_clamped);
    CHECK_NEAR(cache.clamped_x, 3334.0);
    CHECK_NEAR(cache.clamped_y, 1054.0);

    park_geom_cache_invalidate(&cache);
    CHECK(!cache.valid);
    CHECK(cache.generation == 1);
    CHECK(cache.display_count == 0);
    CHECK(!cache.observe_attempted);
    CHECK(!cache.has_clamped);
    CHECK_NEAR(cache.clamped_x, 0.0);
    CHECK_NEAR(cache.clamped_y, 0.0);
    CHECK_NEAR(cache.clamped_dx, 0.0);
    CHECK_NEAR(cache.clamped_dy, 0.0);
    CHECK(!park_geom_cache_matches(&cache, PARK_GEOM_BOTTOM_RIGHT, 0));
    CHECK(!park_geom_cache_get_point(&cache, 500.0, &px, &py));

    CHECK(park_geom_cache_update(&cache, PARK_GEOM_BOTTOM_RIGHT, 0, main,
                                 displays, 2,
                                 PARK_GEOM_DEFAULT_EPSILON));
    CHECK(cache.valid);
    CHECK(cache.generation == 1);
    CHECK(!cache.observe_attempted);
    CHECK(!cache.has_clamped);
    park_geom_cache_observe(&cache, 3359.0, 1079.0, true, 3360.0, 1079.0,
                            2.0);
    CHECK(cache.observe_attempted);
    CHECK(!cache.has_clamped);

    CHECK(park_geom_cache_update(&cache, PARK_GEOM_BOTTOM_LEFT, 0, main,
                                 displays, 0,
                                 PARK_GEOM_DEFAULT_EPSILON));
    CHECK(cache.valid);
    CHECK(cache.display_count == 0);
    CHECK(cache.resolved_corner == PARK_GEOM_BOTTOM_LEFT);
    check_rect(cache.bounds, main);
}

int main(void)
{
    test_single_display_park_points();
    test_display_to_right_resolves_outer_right();
    test_display_to_left_negative_resolves_outer_left();
    test_stacked_equal_edges_tie_break_lower();
    test_l_shaped_topologies();
    test_out_of_range_and_empty_fallback();
    test_left_corner_zero_width_fallback();
    test_frame_offscreen_predicate();
    test_area_and_point_helpers();
    test_cache_invalidation_and_clamped_observation();

    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d park_geom checks passed\n", checks);
    return 0;
}
