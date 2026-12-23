#include "tree.h"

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

#define CHECK_RECT(r, ex, ey, ew, eh)                                          \
    do {                                                                       \
        CHECK_NEAR((r).x, (ex));                                               \
        CHECK_NEAR((r).y, (ey));                                               \
        CHECK_NEAR((r).width, (ew));                                           \
        CHECK_NEAR((r).height, (eh));                                          \
    } while (0)

static void setup_two(Tree *tree, Node **first, Node **second)
{
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(tree, screen);
    *first = tree_insert(tree, NULL, 1, (void *)(uintptr_t)1);
    *second = tree_insert(tree, *first, 2, (void *)(uintptr_t)2);
}

static void setup_three(Tree *tree, Node **w1, Node **w2, Node **w3)
{
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(tree, screen);
    tree_insert(tree, NULL, 1, NULL);
    Node *leaf2 = tree_insert(tree, tree_find_window(tree, 1), 2, NULL);
    tree_insert(tree, leaf2, 3, NULL);
    *w1 = tree_find_window(tree, 1);
    *w2 = tree_find_window(tree, 2);
    *w3 = tree_find_window(tree, 3);
}

static void setup_four(Tree *tree, Node **w1, Node **w2, Node **w3, Node **w4)
{
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(tree, screen);
    tree_insert(tree, NULL, 1, NULL);
    Node *leaf2 = tree_insert(tree, tree_find_window(tree, 1), 2, NULL);
    Node *leaf3 = tree_insert(tree, leaf2, 3, NULL);
    tree_insert(tree, leaf3, 4, NULL);
    *w1 = tree_find_window(tree, 1);
    *w2 = tree_find_window(tree, 2);
    *w3 = tree_find_window(tree, 3);
    *w4 = tree_find_window(tree, 4);
}

static void setup_bsp_2x2(Tree *tree, Node **w1, Node **w2, Node **w3, Node **w4)
{
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(tree, screen);
    tree_insert(tree, NULL, 1, NULL);
    tree_insert(tree, tree_find_window(tree, 1), 2, NULL);
    tree_insert(tree, tree_find_window(tree, 1), 3, NULL);
    tree_insert(tree, tree_find_window(tree, 2), 4, NULL);
    *w1 = tree_find_window(tree, 1);
    *w2 = tree_find_window(tree, 2);
    *w3 = tree_find_window(tree, 3);
    *w4 = tree_find_window(tree, 4);
}

static void test_insert_and_layout(void)
{
    Tree tree;
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(&tree, screen);

    CHECK_NEAR(tree.window_gap, 8.0);
    CHECK_NEAR(tree.top_padding, 0.0);
    CHECK(tree.root == NULL);

    Node *n1 = tree_insert(&tree, NULL, 1, (void *)(uintptr_t)1);
    CHECK(n1 != NULL);
    CHECK(tree.root == n1);
    CHECK(node_is_leaf(n1));
    CHECK(n1->window_id == 1);
    CHECK(n1->ax_ref == (void *)(uintptr_t)1);
    CHECK(!n1->floating);
    CHECK(!n1->hidden);
    CHECK_RECT(n1->rect, 4.0, 4.0, 992.0, 592.0);

    /* Wide leaf splits left/right with ratio 0.5. */
    Node *n2 = tree_insert(&tree, n1, 2, (void *)(uintptr_t)2);
    CHECK(n2 != NULL);
    CHECK(tree.root == n1);
    CHECK(!node_is_leaf(n1));
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK_NEAR(n1->split_ratio, 0.5);
    CHECK(n1->window_id == 0);
    CHECK(n1->ax_ref == NULL);
    CHECK(n1->first_child != NULL && n1->second_child == n2);
    CHECK(n1->first_child->window_id == 1);
    CHECK(n1->first_child->parent == n1);
    CHECK(n2->parent == n1);
    CHECK_RECT(n1->rect, 0.0, 0.0, 1000.0, 600.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(n2->rect, 504.0, 4.0, 492.0, 592.0);
    CHECK_NEAR(n2->rect.x - (tree_find_window(&tree, 1)->rect.x +
                             tree_find_window(&tree, 1)->rect.width),
               8.0);

    /* Tall leaf splits top/bottom. */
    Node *n3 = tree_insert(&tree, n2, 3, NULL);
    CHECK(n3 != NULL);
    CHECK(tree.root->second_child == n2);
    CHECK(n2->split_type == SPLIT_VERTICAL);
    CHECK_NEAR(n2->split_ratio, 0.5);
    CHECK(n2->window_id == 0);
    CHECK(n2->first_child != NULL && n2->second_child == n3);
    CHECK(n2->first_child->window_id == 2);
    CHECK(n3->window_id == 3);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 504.0, 4.0, 492.0, 292.0);
    CHECK_RECT(n3->rect, 504.0, 304.0, 492.0, 292.0);
    CHECK_NEAR(n3->rect.y - (tree_find_window(&tree, 2)->rect.y +
                             tree_find_window(&tree, 2)->rect.height),
               8.0);

    CHECK(tree_insert(&tree, n1, 4, NULL) == NULL);
    CHECK(tree_find_window(&tree, 4) == NULL);

    tree_destroy(&tree);
    CHECK(tree.root == NULL);
}

static void test_insert_preserves_stack_weight(void)
{
    Tree tree;
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(&tree, screen);

    Node *target = tree_insert(&tree, NULL, 1, NULL);
    target->stack_weight = 2.5;
    Node *new_leaf = tree_insert(&tree, target, 2, NULL);
    CHECK(new_leaf != NULL);
    CHECK(target->first_child != NULL);
    CHECK_NEAR(target->first_child->stack_weight, 2.5);
    CHECK_NEAR(new_leaf->stack_weight, 1.0);
    tree_destroy(&tree);
}

static void test_top_padding(void)
{
    Tree tree;
    TreeRect screen = {0.0, 0.0, 800.0, 600.0};
    tree_init(&tree, screen);
    tree_set_gap(&tree, 8.0, 40.0);

    Node *n1 = tree_insert(&tree, NULL, 1, NULL);
    CHECK_RECT(n1->rect, 4.0, 44.0, 792.0, 552.0);

    Node *n2 = tree_insert(&tree, n1, 2, NULL);
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 44.0, 392.0, 552.0);
    CHECK_RECT(n2->rect, 404.0, 44.0, 392.0, 552.0);

    tree_set_gap(&tree, 0.0, 0.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 0.0, 0.0, 400.0, 600.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 400.0, 0.0, 400.0, 600.0);

    tree_destroy(&tree);
}

static void test_rotate(void)
{
    Tree tree;
    Node *n1;
    Node *n2;
    setup_two(&tree, &n1, &n2);

    CHECK(tree_rotate(&tree, NULL, 90));
    CHECK(n1->split_type == SPLIT_VERTICAL);
    CHECK(n1->first_child->window_id == 1);
    CHECK(n1->second_child->window_id == 2);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 992.0, 292.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 304.0, 992.0, 292.0);

    CHECK(!tree_rotate(&tree, NULL, 45));
    CHECK(n1->split_type == SPLIT_VERTICAL);

    /* Second 90-degree turn = 180 degrees: left/right swap. */
    CHECK(tree_rotate(&tree, NULL, 90));
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK(n1->first_child->window_id == 2);
    CHECK(n1->second_child->window_id == 1);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 504.0, 4.0, 492.0, 592.0);

    /* Another 180 degrees returns to the original layout. */
    CHECK(tree_rotate(&tree, NULL, 180));
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK(n1->first_child->window_id == 1);
    CHECK(n1->second_child->window_id == 2);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 504.0, 4.0, 492.0, 592.0);
    tree_destroy(&tree);

    /* Direct 180 and 270 rotations. */
    setup_two(&tree, &n1, &n2);
    CHECK(tree_rotate(&tree, NULL, 180));
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK(n1->first_child->window_id == 2);
    CHECK(n1->second_child->window_id == 1);
    tree_destroy(&tree);

    setup_two(&tree, &n1, &n2);
    CHECK(tree_rotate(&tree, NULL, 270));
    CHECK(n1->split_type == SPLIT_VERTICAL);
    CHECK(n1->first_child->window_id == 2);
    CHECK(n1->second_child->window_id == 1);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 992.0, 292.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 304.0, 992.0, 292.0);
    tree_destroy(&tree);
}

static void test_flip(void)
{
    Tree tree;
    Node *n1;
    Node *n2;
    setup_two(&tree, &n1, &n2);

    CHECK(tree_flip(&tree, NULL, FLIP_VERTICAL));
    CHECK(n1->first_child->window_id == 1);
    CHECK(n1->second_child->window_id == 2);

    CHECK(tree_flip(&tree, NULL, FLIP_HORIZONTAL));
    CHECK(n1->split_type == SPLIT_HORIZONTAL);
    CHECK(n1->first_child->window_id == 2);
    CHECK(n1->second_child->window_id == 1);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 504.0, 4.0, 492.0, 592.0);
    tree_destroy(&tree);

    setup_two(&tree, &n1, &n2);
    CHECK(tree_rotate(&tree, NULL, 90));
    CHECK(n1->split_type == SPLIT_VERTICAL);
    CHECK(tree_flip(&tree, NULL, FLIP_HORIZONTAL));
    CHECK(n1->first_child->window_id == 1);
    CHECK(tree_flip(&tree, NULL, FLIP_VERTICAL));
    CHECK(n1->first_child->window_id == 2);
    CHECK(n1->second_child->window_id == 1);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 992.0, 292.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 304.0, 992.0, 292.0);
    tree_destroy(&tree);
}

static void test_resize(void)
{
    Tree tree;
    Node *n1;
    Node *n2;
    setup_two(&tree, &n1, &n2);

    CHECK(tree_resize(&tree, n1, 0.2));
    CHECK_NEAR(n1->split_ratio, 0.7);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 692.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 704.0, 4.0, 292.0, 592.0);

    CHECK(tree_resize(&tree, n1, -0.9));
    CHECK_NEAR(n1->split_ratio, TREE_MIN_RATIO);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 92.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 104.0, 4.0, 892.0, 592.0);

    CHECK(tree_set_ratio(&tree, n1, 0.95));
    CHECK_NEAR(n1->split_ratio, TREE_MAX_RATIO);
    CHECK(tree_resize(&tree, n1, 5.0));
    CHECK_NEAR(n1->split_ratio, TREE_MAX_RATIO);

    CHECK(!tree_resize(&tree, tree_find_window(&tree, 1), 0.1));
    CHECK(!tree_set_ratio(&tree, tree_find_window(&tree, 1), 0.5));
    CHECK(!tree_resize(&tree, NULL, 0.1));
    tree_destroy(&tree);
}

static void test_neighbor_and_biggest(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    CHECK(tree_biggest(&tree) == w1);

    CHECK(tree_neighbor(&tree, w1, DIR_NORTH) == NULL);
    CHECK(tree_neighbor(&tree, w1, DIR_SOUTH) == NULL);
    CHECK(tree_neighbor(&tree, w1, DIR_WEST) == NULL);
    CHECK(tree_neighbor(&tree, w1, DIR_EAST) == w2);

    CHECK(tree_neighbor(&tree, w2, DIR_NORTH) == NULL);
    CHECK(tree_neighbor(&tree, w2, DIR_SOUTH) == w3);
    CHECK(tree_neighbor(&tree, w2, DIR_EAST) == NULL);
    CHECK(tree_neighbor(&tree, w2, DIR_WEST) == w1);

    CHECK(tree_neighbor(&tree, w3, DIR_NORTH) == w2);
    CHECK(tree_neighbor(&tree, w3, DIR_SOUTH) == NULL);
    CHECK(tree_neighbor(&tree, w3, DIR_EAST) == NULL);
    CHECK(tree_neighbor(&tree, w3, DIR_WEST) == w1);

    CHECK(tree_neighbor(&tree, tree.root, DIR_EAST) == NULL);
    CHECK(tree_neighbor(&tree, w1, (Direction)99) == NULL);

    CHECK(tree_resize(&tree, tree.root, -0.3));
    CHECK_NEAR(tree.root->split_ratio, 0.2);
    CHECK(tree_biggest(&tree) == w2);
    CHECK(tree_neighbor(&tree, w1, DIR_EAST) == w2);
    CHECK(tree_neighbor(&tree, w2, DIR_WEST) == w1);

    tree_destroy(&tree);
}

static void test_swap(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    TreeRect w1_rect = w1->rect;
    TreeRect w3_rect = w3->rect;
    w1->floating = true;
    w1->hidden = true;

    CHECK(tree_swap(&tree, w1, w3));
    CHECK(w1->window_id == 3);
    CHECK(w3->window_id == 1);
    CHECK(!w1->floating && !w1->hidden);
    CHECK(w3->floating && w3->hidden);
    CHECK(tree_find_window(&tree, 1) == w3);
    CHECK(tree_find_window(&tree, 3) == w1);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, w3_rect.x, w3_rect.y,
               w3_rect.width, w3_rect.height);
    CHECK_RECT(tree_find_window(&tree, 3)->rect, w1_rect.x, w1_rect.y,
               w1_rect.width, w1_rect.height);

    CHECK(tree_swap(&tree, w1, w1));
    CHECK(!tree_swap(&tree, tree.root, w1));
    CHECK(!tree_swap(&tree, w1, tree.root));
    CHECK(tree_find_window(&tree, 1) == w3);
    CHECK(tree_find_window(&tree, 3) == w1);

    (void)w2;
    tree_destroy(&tree);
}

static void test_remove(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    Node *root = tree.root;
    CHECK(tree_remove(&tree, w3));
    CHECK(tree.root == root);
    CHECK(root->first_child == w1);
    CHECK(root->second_child == w2);
    CHECK(w2->parent == root);
    CHECK(node_is_leaf(w2));
    CHECK(tree_find_window(&tree, 3) == NULL);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 592.0);

    CHECK(tree_remove(&tree, w2));
    CHECK(tree.root == w1);
    CHECK(w1->parent == NULL);
    CHECK(node_is_leaf(w1));
    CHECK_RECT(w1->rect, 4.0, 4.0, 992.0, 592.0);

    CHECK(tree_remove(&tree, w1));
    CHECK(tree.root == NULL);
    Node detached = {0};
    CHECK(!tree_remove(&tree, &detached));
    CHECK(!tree_remove(&tree, NULL));
    tree_destroy(&tree);

    /* Removing the root internal node frees the whole subtree. */
    setup_three(&tree, &w1, &w2, &w3);
    CHECK(tree_remove(&tree, tree.root));
    CHECK(tree.root == NULL);
    tree_destroy(&tree);
}

static bool rects_overlap(TreeRect a, TreeRect b)
{
    double ax2 = a.x + a.width;
    double ay2 = a.y + a.height;
    double bx2 = b.x + b.width;
    double by2 = b.y + b.height;
    return a.x < bx2 - 1e-6 && b.x < ax2 - 1e-6 &&
           a.y < by2 - 1e-6 && b.y < ay2 - 1e-6;
}

static void test_master_stack_layouts(void)
{
    Tree tree;
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};

    /* Single window with top padding and default gap. */
    tree_init(&tree, screen);
    tree_set_gap(&tree, 8.0, 38.0);
    Node *n1 = tree_insert(&tree, NULL, 1, NULL);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK_RECT(n1->rect, 4.0, 42.0, 992.0, 554.0);
    tree_destroy(&tree);

    /* Two windows: 50/50 split. */
    tree_init(&tree, screen);
    tree_insert(&tree, NULL, 1, NULL);
    tree_insert(&tree, tree_find_window(&tree, 1), 2, NULL);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    Node *a1 = tree_find_window(&tree, 1);
    Node *a2 = tree_find_window(&tree, 2);
    CHECK_RECT(a1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(a2->rect, 504.0, 4.0, 492.0, 592.0);
    CHECK(!rects_overlap(a1->rect, a2->rect));
    CHECK_NEAR(a2->rect.x - (a1->rect.x + a1->rect.width), 8.0);
    tree_destroy(&tree);

    /* Three windows: 1-to-2 master/stack geometry. */
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 292.0);
    CHECK_RECT(w3->rect, 504.0, 304.0, 492.0, 292.0);
    CHECK_NEAR(w1->rect.width, w2->rect.width);
    CHECK_NEAR(w2->rect.height, w3->rect.height);
    CHECK_NEAR(w3->rect.y - (w2->rect.y + w2->rect.height), 8.0);
    CHECK_NEAR(w2->rect.x - (w1->rect.x + w1->rect.width), 8.0);
    CHECK(!rects_overlap(w1->rect, w2->rect));
    CHECK(!rects_overlap(w1->rect, w3->rect));
    CHECK(!rects_overlap(w2->rect, w3->rect));

    /* Four windows: three equal stack slots on the right. */
    Tree four;
    tree_init(&four, screen);
    tree_insert(&four, NULL, 1, NULL);
    Node *f2 = tree_insert(&four, tree_find_window(&four, 1), 2, NULL);
    Node *f3 = tree_insert(&four, f2, 3, NULL);
    (void)tree_insert(&four, f3, 4, NULL);
    tree_layout_master_stack(four.root, four.bounds, four.window_gap, four.top_padding, 0.5);
    CHECK_RECT(tree_find_window(&four, 1)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&four, 2)->rect, 504.0, 4.0, 492.0, 192.0);
    CHECK_RECT(tree_find_window(&four, 3)->rect, 504.0, 204.0, 492.0, 192.0);
    CHECK_RECT(tree_find_window(&four, 4)->rect, 504.0, 404.0, 492.0, 192.0);
    CHECK(!rects_overlap(tree_find_window(&four, 1)->rect, tree_find_window(&four, 2)->rect));
    CHECK(!rects_overlap(tree_find_window(&four, 2)->rect, tree_find_window(&four, 3)->rect));
    CHECK(!rects_overlap(tree_find_window(&four, 3)->rect, tree_find_window(&four, 4)->rect));
    tree_destroy(&four);

    /* Floating leaf is skipped by Master-Stack layout. */
    TreeRect w2_before = w2->rect;
    w2->floating = true;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w3->rect, 504.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, w2_before.x, w2_before.y, w2_before.width, w2_before.height);
    w2->floating = false;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);

    /* Neighbors and biggest on the 3-window Master-Stack layout. */
    CHECK(tree_neighbor(&tree, w1, DIR_EAST) == w2);
    CHECK(tree_neighbor(&tree, w2, DIR_WEST) == w1);
    CHECK(tree_neighbor(&tree, w3, DIR_WEST) == w1);
    CHECK(tree_neighbor(&tree, w2, DIR_SOUTH) == w3);
    CHECK(tree_neighbor(&tree, w3, DIR_NORTH) == w2);
    CHECK(tree_neighbor(&tree, w1, DIR_NORTH) == NULL);
    CHECK(tree_neighbor(&tree, w1, DIR_SOUTH) == NULL);
    CHECK(tree_biggest(&tree) == w1);

    /* Swap stack window with Master: stack window moves to the left half. */
    CHECK(tree_swap(&tree, w1, w2));
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK(w1->window_id == 2);
    CHECK(w2->window_id == 1);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 504.0, 4.0, 492.0, 292.0);

    /* Ratio clamping: 0.1 -> 0.25, 0.95 -> 0.75. */
    Tree clamp_tree;
    setup_three(&clamp_tree, &w1, &w2, &w3);
    tree_layout_master_stack(clamp_tree.root, clamp_tree.bounds,
                             clamp_tree.window_gap, clamp_tree.top_padding, 0.1);
    CHECK_RECT(w1->rect, 4.0, 4.0, 246.0, 592.0);
    CHECK_RECT(w2->rect, 258.0, 4.0, 738.0, 292.0);
    tree_layout_master_stack(clamp_tree.root, clamp_tree.bounds,
                             clamp_tree.window_gap, clamp_tree.top_padding, 0.95);
    CHECK_RECT(w1->rect, 4.0, 4.0, 738.0, 592.0);
    CHECK_RECT(w2->rect, 750.0, 4.0, 246.0, 292.0);
    tree_destroy(&clamp_tree);

    tree_destroy(&tree);
}

static void test_master_stack_remove(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;

    /* Removing Master from 3 windows leaves former stack top as Master. */
    setup_three(&tree, &w1, &w2, &w3);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK(tree_remove(&tree, w1));
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK(tree_find_window(&tree, 1) == NULL);
    CHECK_RECT(tree_find_window(&tree, 2)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 3)->rect, 504.0, 4.0, 492.0, 592.0);
    tree_destroy(&tree);

    /* Removing a stack window from 3 windows re-tiles remaining 2 as 50/50. */
    setup_three(&tree, &w1, &w2, &w3);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK(tree_remove(&tree, w2));
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap, tree.top_padding, 0.5);
    CHECK(tree_find_window(&tree, 2) == NULL);
    CHECK_RECT(tree_find_window(&tree, 1)->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(tree_find_window(&tree, 3)->rect, 504.0, 4.0, 492.0, 592.0);
    tree_destroy(&tree);
}

static void test_master_stack_weights(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    Node *w4;

    /* Default stack weights are initialized to 1.0. */
    setup_three(&tree, &w1, &w2, &w3);
    CHECK_NEAR(w1->stack_weight, 1.0);
    CHECK_NEAR(w2->stack_weight, 1.0);
    CHECK_NEAR(w3->stack_weight, 1.0);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 292.0);
    CHECK_RECT(w3->rect, 504.0, 304.0, 492.0, 292.0);

    /* Two stack windows split the usable stack height 3:1. */
    w2->stack_weight = 3.0;
    w3->stack_weight = 1.0;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 438.0);
    CHECK_RECT(w3->rect, 504.0, 450.0, 492.0, 146.0);
    CHECK(!rects_overlap(w1->rect, w2->rect));
    CHECK(!rects_overlap(w1->rect, w3->rect));
    CHECK(!rects_overlap(w2->rect, w3->rect));
    CHECK_NEAR(w3->rect.y - (w2->rect.y + w2->rect.height), 8.0);
    CHECK_NEAR(w3->rect.y + w3->rect.height, 596.0);
    tree_destroy(&tree);

    /* Three stack windows split 2:1:1 and the last window takes the rest. */
    setup_four(&tree, &w1, &w2, &w3, &w4);
    CHECK_NEAR(w4->stack_weight, 1.0);
    w2->stack_weight = 2.0;
    w3->stack_weight = 1.0;
    w4->stack_weight = 1.0;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 288.0);
    CHECK_RECT(w3->rect, 504.0, 300.0, 492.0, 144.0);
    CHECK_RECT(w4->rect, 504.0, 452.0, 492.0, 144.0);
    CHECK(!rects_overlap(w2->rect, w3->rect));
    CHECK(!rects_overlap(w3->rect, w4->rect));
    CHECK_NEAR(w3->rect.y - (w2->rect.y + w2->rect.height), 8.0);
    CHECK_NEAR(w4->rect.y - (w3->rect.y + w3->rect.height), 8.0);
    CHECK_NEAR(w4->rect.y + w4->rect.height, 596.0);

    /* Non-positive weights fall back to 1.0 (equal 192 px slots). */
    w2->stack_weight = 0.0;
    w3->stack_weight = -2.0;
    w4->stack_weight = 1.0;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 192.0);
    CHECK_RECT(w3->rect, 504.0, 204.0, 492.0, 192.0);
    CHECK_RECT(w4->rect, 504.0, 404.0, 492.0, 192.0);
    tree_destroy(&tree);
}

static void test_master_stack_vertical_resize(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    Node *w4;
    Node *partner = NULL;
    double prev_target = 0.0;
    double prev_partner = 0.0;

    /* Two stack windows: growing the top one shrinks the bottom one. */
    setup_three(&tree, &w1, &w2, &w3);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    TreeRect w2_before = w2->rect;
    TreeRect w3_before = w3->rect;
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 40.0, 584.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(prev_target, 1.0);
    CHECK_NEAR(prev_partner, 1.0);
    CHECK_NEAR(w2->stack_weight, 1.0 + 40.0 / 584.0 * 2.0);
    CHECK_NEAR(w3->stack_weight, 2.0 - w2->stack_weight);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 332.0);
    CHECK_RECT(w3->rect, 504.0, 344.0, 492.0, 252.0);
    CHECK_NEAR(w2->rect.height + w3->rect.height, 584.0);
    CHECK_NEAR(w2->rect.height + w3->rect.height + 8.0, 592.0);
    CHECK_NEAR(w3->rect.y + w3->rect.height, 596.0);
    CHECK(!rects_overlap(w2->rect, w3->rect));

    /* Restoring saved weights restores the original rectangles. */
    w2->stack_weight = prev_target;
    w3->stack_weight = prev_partner;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w2->rect, w2_before.x, w2_before.y,
               w2_before.width, w2_before.height);
    CHECK_RECT(w3->rect, w3_before.x, w3_before.y,
               w3_before.width, w3_before.height);
    tree_destroy(&tree);

    /* Three stack windows: top grows, middle shrinks, bottom stays put. */
    setup_four(&tree, &w1, &w2, &w3, &w4);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    TreeRect o2 = w2->rect;
    TreeRect o3 = w3->rect;
    TreeRect o4 = w4->rect;
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 48.0, 576.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(w2->stack_weight, 1.25);
    CHECK_NEAR(w3->stack_weight, 0.75);
    CHECK_NEAR(w4->stack_weight, 1.0);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 592.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 240.0);
    CHECK_RECT(w3->rect, 504.0, 252.0, 492.0, 144.0);
    CHECK_RECT(w4->rect, 504.0, 404.0, 492.0, 192.0);
    CHECK_NEAR(w4->rect.x, o4.x);
    CHECK_NEAR(w4->rect.y, o4.y);
    CHECK_NEAR(w4->rect.width, o4.width);
    CHECK_NEAR(w4->rect.height, o4.height);
    CHECK_NEAR(w2->rect.height + w3->rect.height + w4->rect.height, 576.0);
    CHECK_NEAR(w2->rect.height + w3->rect.height + w4->rect.height + 16.0,
               592.0);
    CHECK(!rects_overlap(w2->rect, w3->rect));
    CHECK(!rects_overlap(w3->rect, w4->rect));
    CHECK(!rects_overlap(w2->rect, w4->rect));

    /* Roll back to the exact original slot heights. */
    w2->stack_weight = prev_target;
    w3->stack_weight = prev_partner;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w2->rect, o2.x, o2.y, o2.width, o2.height);
    CHECK_RECT(w3->rect, o3.x, o3.y, o3.width, o3.height);
    CHECK_RECT(w4->rect, o4.x, o4.y, o4.width, o4.height);

    /* Growing the bottom stack window shrinks its upper neighbor. */
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w4, "bottom", 32.0, 576.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(w4->stack_weight, 7.0 / 6.0);
    CHECK_NEAR(w3->stack_weight, 5.0 / 6.0);
    CHECK_NEAR(w2->stack_weight, 1.0);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 192.0);
    CHECK_RECT(w3->rect, 504.0, 204.0, 492.0, 160.0);
    CHECK_RECT(w4->rect, 504.0, 372.0, 492.0, 224.0);
    CHECK_NEAR(w2->rect.height + w3->rect.height + w4->rect.height, 576.0);
    CHECK_NEAR(w4->rect.y + w4->rect.height, 596.0);
    CHECK(!rects_overlap(w3->rect, w4->rect));
    w4->stack_weight = prev_target;
    w3->stack_weight = prev_partner;
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_RECT(w4->rect, o4.x, o4.y, o4.width, o4.height);
    CHECK_RECT(w3->rect, o3.x, o3.y, o3.width, o3.height);

    /* Partner weight clamps at min_frac, then a further push is a no-op. */
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 10000.0, 576.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(w3->stack_weight, 0.36);
    CHECK_NEAR(w2->stack_weight, 1.64);
    CHECK_NEAR(w4->stack_weight, 1.0);
    tree_layout_master_stack(tree.root, tree.bounds, tree.window_gap,
                             tree.top_padding, 0.5);
    CHECK_NEAR(w2->rect.height + w3->rect.height + w4->rect.height, 576.0);
    CHECK_NEAR(w3->rect.height, 192.0 * 0.36);
    CHECK_NEAR(w4->rect.y, 404.0);
    CHECK_NEAR(w4->rect.height, 192.0);
    CHECK(!rects_overlap(w2->rect, w3->rect));
    CHECK(!rects_overlap(w3->rect, w4->rect));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 100.0, 576.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK_NEAR(w3->stack_weight, 0.36);
    CHECK_NEAR(w2->stack_weight, 1.64);

    /* Target weight clamps at min_frac too. */
    w2->stack_weight = 1.0;
    w3->stack_weight = 1.0;
    w4->stack_weight = 1.0;
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w2, "top", 10000.0, 576.0, 0.12,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(w2->stack_weight, 0.36);
    CHECK_NEAR(w3->stack_weight, 1.64);

    /* When k * min_frac > 1, min_w is capped to (0.9 / k) * total_w. */
    w2->stack_weight = 1.0;
    w3->stack_weight = 1.0;
    w4->stack_weight = 1.0;
    CHECK(tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 10000.0, 576.0, 0.5,
        &partner, &prev_target, &prev_partner));
    CHECK(partner == w3);
    CHECK_NEAR(w2->stack_weight, 1.1);
    CHECK_NEAR(w3->stack_weight, 0.9);

    /* Invalid calls. */
    CHECK(!tree_resize_master_stack_vertical(
        NULL, w2, "bottom", 10.0, 576.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, NULL, "bottom", 10.0, 576.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w2, "left", 10.0, 576.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 0.0, 576.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 10.0, 1.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w1, "bottom", 10.0, 576.0, 0.12, NULL, NULL, NULL));
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, tree.root, "bottom", 10.0, 576.0, 0.12, NULL, NULL, NULL));
    tree_destroy(&tree);

    /* Fewer than two stack windows cannot be resized vertically. */
    setup_two(&tree, &w1, &w2);
    CHECK(!tree_resize_master_stack_vertical(
        tree.root, w2, "bottom", 10.0, 592.0, 0.12, NULL, NULL, NULL));
    tree_destroy(&tree);
}

static void test_bsp_2x2_vertical_resize(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    Node *w4;
    Node *ancestor = NULL;
    double prev_ratio = 0.0;

    setup_bsp_2x2(&tree, &w1, &w2, &w3, &w4);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 292.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 292.0);
    CHECK_RECT(w3->rect, 4.0, 304.0, 492.0, 292.0);
    CHECK_RECT(w4->rect, 504.0, 304.0, 492.0, 292.0);

    /* Upper-left quarter: growing it shrinks the lower-left quarter. */
    Node *left_parent = w1->parent;
    CHECK(tree_resize_bsp_vertical(&tree, w1, "bottom", 60.0,
                                   &ancestor, &prev_ratio));
    CHECK(ancestor == left_parent);
    CHECK(ancestor->split_type == SPLIT_VERTICAL);
    CHECK_NEAR(prev_ratio, 0.5);
    CHECK_NEAR(left_parent->split_ratio, 0.6);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 352.0);
    CHECK_RECT(w3->rect, 4.0, 364.0, 492.0, 232.0);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 292.0);
    CHECK_RECT(w4->rect, 504.0, 304.0, 492.0, 292.0);
    CHECK(!rects_overlap(w1->rect, w3->rect));
    CHECK_NEAR(w3->rect.y - (w1->rect.y + w1->rect.height), 8.0);
    CHECK_NEAR(w1->rect.height + w3->rect.height + 8.0, 592.0);
    CHECK_NEAR(w3->rect.y + w3->rect.height, 596.0);

    /* Lower-right quarter: bottom edge grows upward and shrinks its neighbor. */
    Node *right_parent = w4->parent;
    CHECK(tree_resize_bsp_vertical(&tree, w4, "bottom", 48.0,
                                   &ancestor, &prev_ratio));
    CHECK(ancestor == right_parent);
    CHECK(ancestor->split_type == SPLIT_VERTICAL);
    CHECK_NEAR(prev_ratio, 0.5);
    CHECK_NEAR(right_parent->split_ratio, 0.42);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 244.0);
    CHECK_RECT(w4->rect, 504.0, 256.0, 492.0, 340.0);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 352.0);
    CHECK_RECT(w3->rect, 4.0, 364.0, 492.0, 232.0);
    CHECK(!rects_overlap(w2->rect, w4->rect));
    CHECK_NEAR(w4->rect.y - (w2->rect.y + w2->rect.height), 8.0);
    CHECK_NEAR(w2->rect.height + w4->rect.height + 8.0, 592.0);
    CHECK_NEAR(w4->rect.y + w4->rect.height, 596.0);
    Node *all[4] = {w1, w2, w3, w4};
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 4; j++) {
            CHECK(!rects_overlap(all[i]->rect, all[j]->rect));
        }
    }
    tree_destroy(&tree);

    /* Clamping keeps both sides valid and non-overlapping. */
    setup_bsp_2x2(&tree, &w1, &w2, &w3, &w4);
    left_parent = w1->parent;
    CHECK(tree_resize_bsp_vertical(&tree, w1, "bottom", 10000.0,
                                   &ancestor, &prev_ratio));
    CHECK(ancestor == left_parent);
    CHECK_NEAR(left_parent->split_ratio, TREE_MAX_RATIO);
    CHECK_RECT(w1->rect, 4.0, 4.0, 492.0, 532.0);
    CHECK_RECT(w3->rect, 4.0, 544.0, 492.0, 52.0);
    CHECK(!rects_overlap(w1->rect, w3->rect));
    CHECK_NEAR(w3->rect.y + w3->rect.height, 596.0);

    right_parent = w4->parent;
    CHECK(tree_resize_bsp_vertical(&tree, w4, "top", -10000.0,
                                   &ancestor, &prev_ratio));
    CHECK(ancestor == right_parent);
    CHECK_NEAR(right_parent->split_ratio, TREE_MIN_RATIO);
    CHECK_RECT(w2->rect, 504.0, 4.0, 492.0, 52.0);
    CHECK_RECT(w4->rect, 504.0, 64.0, 492.0, 532.0);
    CHECK(!rects_overlap(w2->rect, w4->rect));
    CHECK_NEAR(w4->rect.y + w4->rect.height, 596.0);
    tree_destroy(&tree);

    /* All four quarters resolve their nearest vertical split ancestor. */
    setup_bsp_2x2(&tree, &w1, &w2, &w3, &w4);
    Node *leaves[4] = {w1, w2, w3, w4};
    for (int i = 0; i < 4; i++) {
        ancestor = NULL;
        CHECK(tree_resize_bsp_vertical(&tree, leaves[i], "bottom", 6.0,
                                       &ancestor, &prev_ratio));
        CHECK(ancestor == leaves[i]->parent);
        CHECK(ancestor != NULL && ancestor->split_type == SPLIT_VERTICAL);
    }
    for (int i = 0; i < 4; i++) {
        ancestor = NULL;
        CHECK(tree_resize_bsp_vertical(&tree, leaves[i], "top", -6.0,
                                       &ancestor, &prev_ratio));
        CHECK(ancestor == leaves[i]->parent);
        CHECK(ancestor != NULL && ancestor->split_type == SPLIT_VERTICAL);
    }
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 4; j++) {
            CHECK(!rects_overlap(leaves[i]->rect, leaves[j]->rect));
        }
    }
    tree_destroy(&tree);

    /* A horizontal-only split cannot serve a vertical resize. */
    setup_two(&tree, &w1, &w2);
    CHECK(!tree_resize_bsp_vertical(&tree, w1, "top", 10.0, NULL, NULL));
    CHECK(!tree_resize_bsp_vertical(&tree, w1, "left", 10.0, NULL, NULL));
    CHECK(!tree_resize_bsp_vertical(NULL, w1, "top", 10.0, NULL, NULL));
    CHECK(!tree_resize_bsp_vertical(&tree, NULL, "top", 10.0, NULL, NULL));
    CHECK(!tree_resize_bsp_vertical(&tree, tree.root, "top", 10.0, NULL, NULL));
    tree_destroy(&tree);
}

static void test_balance_and_preselect(void)
{
    Tree tree;
    tree_init(&tree, (TreeRect){0.0, 0.0, 1000.0, 600.0});
    tree_set_gap(&tree, 0.0, 0.0);

    CHECK(!tree_balance(&tree, NULL));

    Node *a = tree_insert(&tree, NULL, 1, NULL);
    CHECK(a != NULL);
    Node *b = tree_insert_dir(&tree, a, 2, NULL, DIR_WEST);
    CHECK(b != NULL);
    CHECK(tree.root->split_type == SPLIT_HORIZONTAL);
    CHECK(tree.root->first_child == b);
    CHECK(tree.root->second_child == tree_find_window(&tree, 1));
    CHECK(b->rect.x == 0.0 && b->rect.width == 500.0);

    Node *c = tree_insert_dir(&tree, b, 3, NULL, DIR_NORTH);
    CHECK(c != NULL);
    CHECK(tree.root->first_child->split_type == SPLIT_VERTICAL);
    CHECK(tree.root->first_child->first_child == c);
    CHECK(c->rect.y == 0.0 && c->rect.height == 300.0);

    CHECK(tree_set_ratio(&tree, tree.root, 0.75));
    CHECK(tree_set_ratio(&tree, tree.root->first_child, 0.25));
    c->stack_weight = 3.5;

    CHECK(tree_balance(&tree, NULL));
    CHECK(tree.root->split_ratio == 0.5);
    CHECK(tree.root->first_child->split_ratio == 0.5);
    CHECK(c->stack_weight == 1.0);
    CHECK(c->rect.width == 500.0 && c->rect.height == 300.0);

    tree_destroy(&tree);
}

static void test_floating_layout_two_windows(void)
{
    Tree tree;
    Node *n1;
    Node *n2;
    setup_two(&tree, &n1, &n2);
    Node *w1 = tree_find_window(&tree, 1);
    Node *w2 = tree_find_window(&tree, 2);

    CHECK(tree_set_ratio(&tree, n1, 0.3));
    TreeRect w1_before = w1->rect;
    CHECK_RECT(w1_before, 4.0, 4.0, 292.0, 592.0);
    CHECK_RECT(w2->rect, 304.0, 4.0, 692.0, 592.0);

    w1->floating = true;
    tree_layout(&tree);
    CHECK_NEAR(n1->split_ratio, 0.3);
    CHECK_RECT(w1->rect, w1_before.x, w1_before.y,
               w1_before.width, w1_before.height);
    CHECK_RECT(w2->rect, 4.0, 4.0, 992.0, 592.0);

    w1->floating = false;
    tree_layout(&tree);
    CHECK_NEAR(n1->split_ratio, 0.3);
    CHECK_RECT(w1->rect, 4.0, 4.0, 292.0, 592.0);
    CHECK_RECT(w2->rect, 304.0, 4.0, 692.0, 592.0);
    tree_destroy(&tree);
}

static void test_floating_layout_single_window(void)
{
    Tree tree;
    TreeRect screen = {0.0, 0.0, 1000.0, 600.0};
    tree_init(&tree, screen);
    Node *w1 = tree_insert(&tree, NULL, 1, NULL);
    w1->floating = true;
    w1->rect = (TreeRect){10.0, 20.0, 300.0, 200.0};

    tree_layout(&tree);
    CHECK(node_is_leaf(w1));
    CHECK_RECT(w1->rect, 10.0, 20.0, 300.0, 200.0);
    tree_destroy(&tree);
}

static void test_floating_layout_subtree(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    TreeRect w2_before = w2->rect;
    TreeRect w3_before = w3->rect;
    w2->floating = true;
    w3->floating = true;
    tree_layout(&tree);

    CHECK_RECT(w1->rect, 4.0, 4.0, 992.0, 592.0);
    CHECK_RECT(w2->rect, w2_before.x, w2_before.y,
               w2_before.width, w2_before.height);
    CHECK_RECT(w3->rect, w3_before.x, w3_before.y,
               w3_before.width, w3_before.height);
    tree_destroy(&tree);
}

static void test_bsp_vertical_resize_floating_branch(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    Node *ancestor = NULL;
    double prev_ratio = 0.0;

    /* Dead vertical ancestor with no live vertical above: fail unchanged. */
    setup_three(&tree, &w1, &w2, &w3);
    Node *vertical = w3->parent;
    CHECK(vertical != NULL && vertical->split_type == SPLIT_VERTICAL);
    w2->floating = true;
    CHECK(!tree_resize_bsp_vertical(&tree, w3, "bottom", 10.0,
                                    &ancestor, &prev_ratio));
    CHECK(ancestor == NULL);
    CHECK_NEAR(vertical->split_ratio, 0.5);
    tree_destroy(&tree);

    /* Dead vertical under a live vertical: skip dead, resize live parent. */
    tree_init(&tree, (TreeRect){0.0, 0.0, 1000.0, 600.0});
    Node *root_leaf = tree_insert(&tree, NULL, 1, NULL);
    Node *leaf2 = tree_insert_dir(&tree, root_leaf, 2, NULL, DIR_SOUTH);
    Node *leaf3 = tree_insert_dir(&tree, leaf2, 3, NULL, DIR_SOUTH);
    Node *live = tree.root;
    Node *dead = leaf2;
    Node *floating_leaf = tree_find_window(&tree, 2);
    CHECK(live != NULL && live->split_type == SPLIT_VERTICAL);
    CHECK(dead != NULL && dead->split_type == SPLIT_VERTICAL);
    floating_leaf->floating = true;

    ancestor = NULL;
    CHECK(tree_resize_bsp_vertical(&tree, leaf3, "bottom", 30.0,
                                   &ancestor, &prev_ratio));
    CHECK(ancestor == live);
    CHECK_NEAR(prev_ratio, 0.5);
    CHECK_NEAR(live->split_ratio, 0.45);
    CHECK_NEAR(dead->split_ratio, 0.5);
    tree_destroy(&tree);
}

static void test_neighbor_skips_floating(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    w2->floating = true;
    w2->rect = (TreeRect){500.0, 4.0, 100.0, 100.0};
    CHECK(tree_neighbor(&tree, w1, DIR_EAST) == w3);
    tree_destroy(&tree);

    Node *n1;
    Node *n2;
    setup_two(&tree, &n1, &n2);
    Node *a1 = tree_find_window(&tree, 1);
    Node *a2 = tree_find_window(&tree, 2);
    a2->floating = true;
    a2->rect = (TreeRect){500.0, 4.0, 100.0, 100.0};
    CHECK(tree_neighbor(&tree, a1, DIR_EAST) == NULL);
    tree_destroy(&tree);
}

static void test_biggest_prefers_tiled(void)
{
    Tree tree;
    Node *w1;
    Node *w2;
    Node *w3;
    setup_three(&tree, &w1, &w2, &w3);

    w1->floating = true;
    w1->rect = (TreeRect){0.0, 0.0, 2000.0, 2000.0};
    CHECK(tree_biggest(&tree) == w2);

    w2->floating = true;
    w3->floating = true;
    w2->rect = (TreeRect){0.0, 0.0, 100.0, 100.0};
    w3->rect = (TreeRect){0.0, 0.0, 50.0, 50.0};
    CHECK(tree_biggest(&tree) == w1);
    tree_destroy(&tree);
}

int main(void)
{
    test_insert_and_layout();
    test_insert_preserves_stack_weight();
    test_top_padding();
    test_rotate();
    test_flip();
    test_resize();
    test_neighbor_and_biggest();
    test_swap();
    test_remove();
    test_master_stack_layouts();
    test_master_stack_remove();
    test_master_stack_weights();
    test_master_stack_vertical_resize();
    test_bsp_2x2_vertical_resize();
    test_floating_layout_two_windows();
    test_floating_layout_single_window();
    test_floating_layout_subtree();
    test_bsp_vertical_resize_floating_branch();
    test_neighbor_skips_floating();
    test_biggest_prefers_tiled();
    test_balance_and_preselect();

    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d tree checks passed\n", checks);
    return 0;
}
