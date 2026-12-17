#ifndef BSPM_TREE_H
#define BSPM_TREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TREE_DEFAULT_WINDOW_GAP 8.0
#define TREE_DEFAULT_TOP_PADDING 0.0
#define TREE_MIN_RATIO 0.1
#define TREE_MAX_RATIO 0.9

typedef struct {
    double x;
    double y;
    double width;
    double height;
} TreeRect;

/*
 * SPLIT_HORIZONTAL splits along the x axis: first child is left, second is right.
 * SPLIT_VERTICAL splits along the y axis: first child is top, second is bottom.
 */
typedef enum {
    SPLIT_NONE = 0,
    SPLIT_HORIZONTAL,
    SPLIT_VERTICAL
} SplitType;

typedef enum {
    DIR_NORTH = 0,
    DIR_SOUTH,
    DIR_EAST,
    DIR_WEST
} Direction;

typedef enum {
    FLIP_HORIZONTAL = 0,
    FLIP_VERTICAL
} FlipAxis;

typedef enum {
    TREE_LAYOUT_BSP = 0,
    TREE_LAYOUT_MASTER_STACK = 1
} TreeLayoutMode;

typedef struct Node {
    TreeRect rect;
    SplitType split_type;
    double split_ratio;
    double stack_weight;
    uint32_t window_id;
    void *ax_ref; /* Non-owning; the daemon is responsible for CFRelease(). */
    struct Node *parent;
    struct Node *first_child;
    struct Node *second_child;
    bool floating;
    bool hidden;
} Node;

typedef struct Tree {
    Node *root;
    TreeRect bounds;
    double window_gap;
    double top_padding;
} Tree;

/* Initialize an empty tree with the default gap (8) and no top padding. */
void tree_init(Tree *tree, TreeRect bounds);

/* Update spacing parameters and recompute the layout. Negative values become 0. */
void tree_set_gap(Tree *tree, double window_gap, double top_padding);

/* Free every node. Does not release ax_ref (non-owning). */
void tree_destroy(Tree *tree);

/*
 * Recompute geometry from bounds minus top_padding.
 * Every leaf is inset by window_gap / 2 on each side, so adjacent windows are
 * separated by window_gap and outer windows sit window_gap / 2 from the edge.
 */
void tree_layout(Tree *tree);

/*
 * Master-Stack layout: the first tiled leaf (DFS order) is the master on the
 * left at master_ratio of the usable width; all remaining tiled leaves are
 * stacked vertically in the right column proportionally to stack_weight
 * (non-positive weights fall back to 1.0). The last stack window takes the
 * remaining height so the bottom edge matches the area exactly. master_ratio
 * is clamped to [0.25, 0.75]. Floating leaves are skipped. Spacing follows
 * tree_layout().
 */
void tree_layout_master_stack(Node *root, TreeRect bounds,
                              double window_gap, double top_padding,
                              double master_ratio);

/*
 * Proportionally resize a non-master stack leaf in Master-Stack layout.
 * edge must be "top" or "bottom"; dy is the signed pixel delta, usable_h is
 * the stack's usable height excluding gaps and min_frac is the minimum share
 * of one stack window. Only target and its adjacent stack partner exchange
 * weight, keeping their sum constant. On success writes the partner node and
 * the previous target/partner stack_weight values when out_* are non-NULL.
 */
bool tree_resize_master_stack_vertical(
    Node *root,
    Node *target,
    const char *edge,
    double dy,
    double usable_h,
    double min_frac,
    Node **out_partner,
    double *out_prev_target_weight,
    double *out_prev_partner_weight);

/*
 * Resize a tiled BSP leaf vertically by dy pixels from edge ("top"/"bottom").
 * Finds the nearest vertical split ancestor (falling back to the opposite
 * accessible split for extreme leaves), clamps split_ratio to
 * [TREE_MIN_RATIO, TREE_MAX_RATIO] and recomputes layout. Positive dy expands
 * the leaf from the "bottom" edge and negative dy expands it from the "top"
 * edge regardless of whether the leaf is in the upper or lower half. Stores
 * the resized ancestor and its previous split_ratio when out_* are non-NULL.
 */
bool tree_resize_bsp_vertical(Tree *tree, Node *leaf, const char *edge,
                              double dy, Node **out_ancestor,
                              double *out_prev_ratio);

/*
 * Insert a new window. If the tree is empty, create the root leaf.
 * Otherwise target must be a leaf: it becomes an internal node whose first
 * child holds the old window and whose second child holds the new window.
 * The split is made along the longer side with split_ratio = 0.5.
 * Returns the new leaf, or NULL on failure.
 */
Node *tree_insert(Tree *tree, Node *target, uint32_t window_id, void *ax_ref);

/*
 * Insert a new window relative to target along an explicit direction.
 * DIR_WEST / DIR_EAST split horizontally (new leaf first / second);
 * DIR_NORTH / DIR_SOUTH split vertically (new leaf first / second).
 */
Node *tree_insert_dir(Tree *tree, Node *target, uint32_t window_id,
                      void *ax_ref, Direction dir);

/*
 * Remove a node and its subtree, collapsing its parent by promoting the sibling.
 * Returns true on success, false for invalid arguments.
 */
bool tree_remove(Tree *tree, Node *node);

/*
 * Swap the window payload (window_id, ax_ref, floating, hidden) of two leaves.
 * Layout is recomputed afterwards. Internal nodes cannot be swapped.
 */
bool tree_swap(Tree *tree, Node *a, Node *b);

/*
 * Rotate a subtree (NULL means the whole tree) clockwise by 90, 180 or 270
 * degrees. Layout is recomputed afterwards.
 */
bool tree_rotate(Tree *tree, Node *subtree, int degrees);

/*
 * Mirror a subtree (NULL means the whole tree) horizontally (left/right) or
 * vertically (top/bottom). Layout is recomputed afterwards.
 */
bool tree_flip(Tree *tree, Node *subtree, FlipAxis axis);

/*
 * Adjust split_ratio of an internal node by delta, clamped to
 * [TREE_MIN_RATIO, TREE_MAX_RATIO], and recompute layout.
 */
bool tree_resize(Tree *tree, Node *node, double delta);

/* Set split_ratio of an internal node, clamped, and recompute layout. */
bool tree_set_ratio(Tree *tree, Node *node, double ratio);

/*
 * Reset every internal split_ratio in subtree (NULL means whole tree) to 0.5
 * and every leaf stack_weight to 1.0, then recompute layout.
 */
bool tree_balance(Tree *tree, Node *subtree);

/*
 * Find the nearest leaf in the given direction using tiled geometry.
 * Returns NULL if there is no neighbor in that direction.
 */
Node *tree_neighbor(const Tree *tree, const Node *node, Direction dir);

/* Return the leaf with the largest area, or NULL if the tree is empty. */
Node *tree_biggest(const Tree *tree);

/* Return the leaf holding window_id, or NULL if it is not in the tree. */
Node *tree_find_window(const Tree *tree, uint32_t window_id);

/* True if the node exists and has no children. */
bool node_is_leaf(const Node *node);

#endif /* BSPM_TREE_H */
