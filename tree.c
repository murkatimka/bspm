#include "tree.h"

#include <stdlib.h>

#define EPSILON 1e-6

static bool node_is_internal(const Node *node)
{
    return node != NULL && node->first_child != NULL && node->second_child != NULL;
}

bool node_is_leaf(const Node *node)
{
    return node != NULL && node->first_child == NULL && node->second_child == NULL;
}

static double clamp_ratio(double ratio)
{
    if (!(ratio >= TREE_MIN_RATIO)) {
        return TREE_MIN_RATIO;
    }
    if (ratio > TREE_MAX_RATIO) {
        return TREE_MAX_RATIO;
    }
    return ratio;
}

static Node *node_alloc(uint32_t window_id, void *ax_ref)
{
    Node *node = calloc(1, sizeof(*node));
    if (node == NULL) {
        return NULL;
    }
    node->split_type = SPLIT_NONE;
    node->split_ratio = 0.5;
    node->window_id = window_id;
    node->ax_ref = ax_ref;
    return node;
}

static void destroy_subtree(Node *node)
{
    if (node == NULL) {
        return;
    }
    destroy_subtree(node->first_child);
    destroy_subtree(node->second_child);
    free(node);
}

static void swap_children(Node *node)
{
    Node *tmp = node->first_child;
    node->first_child = node->second_child;
    node->second_child = tmp;
}

static void layout_node(Node *node, TreeRect cell, double gap)
{
    node->rect = cell;

    if (!node_is_internal(node)) {
        double half_gap = gap * 0.5;
        double inset_x = half_gap < cell.width * 0.5 ? half_gap : cell.width * 0.5;
        double inset_y = half_gap < cell.height * 0.5 ? half_gap : cell.height * 0.5;

        node->rect.x = cell.x + inset_x;
        node->rect.y = cell.y + inset_y;
        node->rect.width = cell.width - 2.0 * inset_x;
        node->rect.height = cell.height - 2.0 * inset_y;
        return;
    }

    double ratio = clamp_ratio(node->split_ratio);

    if (node->split_type == SPLIT_HORIZONTAL) {
        double first_width = cell.width * ratio;
        TreeRect first = {cell.x, cell.y, first_width, cell.height};
        TreeRect second = {cell.x + first_width, cell.y, cell.width - first_width, cell.height};
        layout_node(node->first_child, first, gap);
        layout_node(node->second_child, second, gap);
    } else {
        double first_height = cell.height * ratio;
        TreeRect first = {cell.x, cell.y, cell.width, first_height};
        TreeRect second = {cell.x, cell.y + first_height, cell.width, cell.height - first_height};
        layout_node(node->first_child, first, gap);
        layout_node(node->second_child, second, gap);
    }
}

void tree_init(Tree *tree, TreeRect bounds)
{
    if (tree == NULL) {
        return;
    }
    tree->root = NULL;
    tree->bounds = bounds;
    tree->window_gap = TREE_DEFAULT_WINDOW_GAP;
    tree->top_padding = TREE_DEFAULT_TOP_PADDING;
}

void tree_set_gap(Tree *tree, double window_gap, double top_padding)
{
    if (tree == NULL) {
        return;
    }
    tree->window_gap = window_gap < 0.0 ? 0.0 : window_gap;
    tree->top_padding = top_padding < 0.0 ? 0.0 : top_padding;
    tree_layout(tree);
}

void tree_destroy(Tree *tree)
{
    if (tree == NULL) {
        return;
    }
    destroy_subtree(tree->root);
    tree->root = NULL;
}

void tree_layout(Tree *tree)
{
    if (tree == NULL || tree->root == NULL) {
        return;
    }

    double padding = tree->top_padding;
    if (padding < 0.0) {
        padding = 0.0;
    }
    if (padding > tree->bounds.height) {
        padding = tree->bounds.height;
    }

    double gap = tree->window_gap < 0.0 ? 0.0 : tree->window_gap;
    TreeRect available = {
        tree->bounds.x,
        tree->bounds.y + padding,
        tree->bounds.width,
        tree->bounds.height - padding,
    };
    layout_node(tree->root, available, gap);
}

Node *tree_insert(Tree *tree, Node *target, uint32_t window_id, void *ax_ref)
{
    if (tree == NULL) {
        return NULL;
    }

    if (tree->root == NULL) {
        Node *root = node_alloc(window_id, ax_ref);
        if (root == NULL) {
            return NULL;
        }
        tree->root = root;
        tree_layout(tree);
        return root;
    }

    if (target == NULL || !node_is_leaf(target)) {
        return NULL;
    }

    Node *old_leaf = node_alloc(target->window_id, target->ax_ref);
    Node *new_leaf = node_alloc(window_id, ax_ref);
    if (old_leaf == NULL || new_leaf == NULL) {
        free(old_leaf);
        free(new_leaf);
        return NULL;
    }

    old_leaf->floating = target->floating;
    old_leaf->hidden = target->hidden;
    old_leaf->parent = target;
    new_leaf->parent = target;

    target->split_type = target->rect.width >= target->rect.height
                             ? SPLIT_HORIZONTAL
                             : SPLIT_VERTICAL;
    target->split_ratio = 0.5;
    target->window_id = 0;
    target->ax_ref = NULL;
    target->floating = false;
    target->hidden = false;
    target->first_child = old_leaf;
    target->second_child = new_leaf;

    tree_layout(tree);
    return new_leaf;
}

bool tree_remove(Tree *tree, Node *node)
{
    if (tree == NULL || node == NULL) {
        return false;
    }

    if (node->parent == NULL) {
        if (tree->root != node) {
            return false;
        }
        destroy_subtree(node);
        tree->root = NULL;
        return true;
    }

    Node *parent = node->parent;
    Node *sibling = parent->first_child == node ? parent->second_child : parent->first_child;
    Node *grandparent = parent->parent;

    if (grandparent != NULL) {
        if (grandparent->first_child == parent) {
            grandparent->first_child = sibling;
        } else if (grandparent->second_child == parent) {
            grandparent->second_child = sibling;
        } else {
            return false;
        }
    } else {
        tree->root = sibling;
    }

    if (sibling != NULL) {
        sibling->parent = grandparent;
    }

    destroy_subtree(node);
    free(parent);
    tree_layout(tree);
    return true;
}

bool tree_swap(Tree *tree, Node *a, Node *b)
{
    if (tree == NULL || a == NULL || b == NULL) {
        return false;
    }
    if (a == b) {
        return true;
    }
    if (!node_is_leaf(a) || !node_is_leaf(b)) {
        return false;
    }

    uint32_t tmp_id = a->window_id;
    a->window_id = b->window_id;
    b->window_id = tmp_id;

    void *tmp_ref = a->ax_ref;
    a->ax_ref = b->ax_ref;
    b->ax_ref = tmp_ref;

    bool tmp_flag = a->floating;
    a->floating = b->floating;
    b->floating = tmp_flag;

    tmp_flag = a->hidden;
    a->hidden = b->hidden;
    b->hidden = tmp_flag;

    tree_layout(tree);
    return true;
}

static void rotate_90_cw(Node *node)
{
    if (!node_is_internal(node)) {
        return;
    }

    if (node->split_type == SPLIT_HORIZONTAL) {
        node->split_type = SPLIT_VERTICAL;
    } else if (node->split_type == SPLIT_VERTICAL) {
        node->split_type = SPLIT_HORIZONTAL;
        swap_children(node);
    }

    rotate_90_cw(node->first_child);
    rotate_90_cw(node->second_child);
}

bool tree_rotate(Tree *tree, Node *subtree, int degrees)
{
    if (tree == NULL) {
        return false;
    }

    Node *start = subtree != NULL ? subtree : tree->root;
    if (start == NULL) {
        return false;
    }

    int turns;
    switch (degrees) {
    case 90:
        turns = 1;
        break;
    case 180:
        turns = 2;
        break;
    case 270:
        turns = 3;
        break;
    default:
        return false;
    }

    for (int i = 0; i < turns; i++) {
        rotate_90_cw(start);
    }

    tree_layout(tree);
    return true;
}

static void flip_recursive(Node *node, FlipAxis axis)
{
    if (!node_is_internal(node)) {
        return;
    }

    if ((axis == FLIP_HORIZONTAL && node->split_type == SPLIT_HORIZONTAL) ||
        (axis == FLIP_VERTICAL && node->split_type == SPLIT_VERTICAL)) {
        swap_children(node);
    }

    flip_recursive(node->first_child, axis);
    flip_recursive(node->second_child, axis);
}

bool tree_flip(Tree *tree, Node *subtree, FlipAxis axis)
{
    if (tree == NULL || (axis != FLIP_HORIZONTAL && axis != FLIP_VERTICAL)) {
        return false;
    }

    Node *start = subtree != NULL ? subtree : tree->root;
    if (start == NULL) {
        return false;
    }

    flip_recursive(start, axis);
    tree_layout(tree);
    return true;
}

bool tree_set_ratio(Tree *tree, Node *node, double ratio)
{
    if (tree == NULL || !node_is_internal(node)) {
        return false;
    }

    node->split_ratio = clamp_ratio(ratio);
    tree_layout(tree);
    return true;
}

bool tree_resize(Tree *tree, Node *node, double delta)
{
    if (tree == NULL || !node_is_internal(node)) {
        return false;
    }

    return tree_set_ratio(tree, node, node->split_ratio + delta);
}

static double interval_overlap(double a1, double a2, double b1, double b2)
{
    double lo = a1 > b1 ? a1 : b1;
    double hi = a2 < b2 ? a2 : b2;
    return hi > lo ? hi - lo : 0.0;
}

typedef struct {
    const Node *node;
    double gap;
    double overlap;
} NeighborBest;

static void consider_neighbor(NeighborBest *best, const Node *candidate,
                              double gap, double overlap)
{
    if (overlap <= EPSILON) {
        return;
    }
    if (gap < 0.0) {
        gap = 0.0;
    }
    if (best->node == NULL ||
        gap < best->gap - EPSILON ||
        (gap <= best->gap + EPSILON && overlap > best->overlap + EPSILON)) {
        best->node = candidate;
        best->gap = gap;
        best->overlap = overlap;
    }
}

static void find_neighbor_dfs(const Node *node, const Node *target,
                              Direction dir, NeighborBest *best)
{
    if (node == NULL) {
        return;
    }

    if (node != target && node_is_leaf(node)) {
        const TreeRect *r = &node->rect;
        const TreeRect *t = &target->rect;
        double overlap = 0.0;
        double gap = 0.0;
        bool candidate = false;

        switch (dir) {
        case DIR_NORTH:
            if (r->y + r->height <= t->y + EPSILON) {
                overlap = interval_overlap(r->x, r->x + r->width, t->x, t->x + t->width);
                gap = t->y - (r->y + r->height);
                candidate = true;
            }
            break;
        case DIR_SOUTH:
            if (r->y >= t->y + t->height - EPSILON) {
                overlap = interval_overlap(r->x, r->x + r->width, t->x, t->x + t->width);
                gap = r->y - (t->y + t->height);
                candidate = true;
            }
            break;
        case DIR_EAST:
            if (r->x >= t->x + t->width - EPSILON) {
                overlap = interval_overlap(r->y, r->y + r->height, t->y, t->y + t->height);
                gap = r->x - (t->x + t->width);
                candidate = true;
            }
            break;
        case DIR_WEST:
            if (r->x + r->width <= t->x + EPSILON) {
                overlap = interval_overlap(r->y, r->y + r->height, t->y, t->y + t->height);
                gap = t->x - (r->x + r->width);
                candidate = true;
            }
            break;
        }

        if (candidate) {
            consider_neighbor(best, node, gap, overlap);
        }
    }

    find_neighbor_dfs(node->first_child, target, dir, best);
    find_neighbor_dfs(node->second_child, target, dir, best);
}

Node *tree_neighbor(const Tree *tree, const Node *node, Direction dir)
{
    if (tree == NULL || tree->root == NULL || node == NULL || !node_is_leaf(node)) {
        return NULL;
    }
    if (dir != DIR_NORTH && dir != DIR_SOUTH && dir != DIR_EAST && dir != DIR_WEST) {
        return NULL;
    }

    NeighborBest best = {NULL, 0.0, 0.0};
    find_neighbor_dfs(tree->root, node, dir, &best);
    return (Node *)best.node;
}

static void find_biggest_dfs(const Node *node, const Node **best, double *best_area)
{
    if (node == NULL) {
        return;
    }
    if (node_is_leaf(node)) {
        double area = node->rect.width * node->rect.height;
        if (*best == NULL || area > *best_area) {
            *best = node;
            *best_area = area;
        }
        return;
    }
    find_biggest_dfs(node->first_child, best, best_area);
    find_biggest_dfs(node->second_child, best, best_area);
}

Node *tree_biggest(const Tree *tree)
{
    if (tree == NULL || tree->root == NULL) {
        return NULL;
    }
    const Node *best = NULL;
    double best_area = 0.0;
    find_biggest_dfs(tree->root, &best, &best_area);
    return (Node *)best;
}

static Node *find_window_dfs(Node *node, uint32_t window_id)
{
    if (node == NULL) {
        return NULL;
    }
    if (node_is_leaf(node)) {
        return node->window_id == window_id ? node : NULL;
    }
    Node *found = find_window_dfs(node->first_child, window_id);
    if (found != NULL) {
        return found;
    }
    return find_window_dfs(node->second_child, window_id);
}

Node *tree_find_window(const Tree *tree, uint32_t window_id)
{
    if (tree == NULL || tree->root == NULL) {
        return NULL;
    }
    return find_window_dfs(tree->root, window_id);
}
