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
    CHECK(!tree_remove(&tree, w1));
    tree_destroy(&tree);

    /* Removing the root internal node frees the whole subtree. */
    setup_three(&tree, &w1, &w2, &w3);
    CHECK(tree_remove(&tree, tree.root));
    CHECK(tree.root == NULL);
    tree_destroy(&tree);
}

int main(void)
{
    test_insert_and_layout();
    test_top_padding();
    test_rotate();
    test_flip();
    test_resize();
    test_neighbor_and_biggest();
    test_swap();
    test_remove();

    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d tree checks passed\n", checks);
    return 0;
}
