/*
 * NeolyxOS C++ runtime (libnxcxx) - red-black tree primitives behind
 * std::map, std::set, std::multimap and std::multiset.
 *
 * libstdc++'s <bits/stl_tree.h> keeps the node layout and the templates;
 * the colour-and-pointer algorithms are out of line. These are the
 * classic red-black insertion and deletion (Cormen et al., chapter 13) on
 * libstdc++'s header-node representation:
 *
 *   header._M_parent  root          header._M_left   leftmost (begin)
 *   header._M_right   rightmost     header colour    red (marks the header)
 *
 * tests/host/cxx_rbtree_test.cc checks every invariant after randomised
 * insert and erase sequences.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <bits/stl_tree.h>

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION

namespace {

typedef _Rb_tree_node_base node;

node *increment(node *x) noexcept {
    if (x->_M_right != nullptr) {
        x = x->_M_right;
        while (x->_M_left != nullptr) x = x->_M_left;
    } else {
        node *y = x->_M_parent;
        while (x == y->_M_right) {
            x = y;
            y = y->_M_parent;
        }
        // x is the header when the tree has one node and we started at the root
        if (x->_M_right != y) x = y;
    }
    return x;
}

node *decrement(node *x) noexcept {
    if (x->_M_color == _S_red && x->_M_parent->_M_parent == x) {
        // x is the header (end()): its predecessor is the rightmost node
        x = x->_M_right;
    } else if (x->_M_left != nullptr) {
        node *y = x->_M_left;
        while (y->_M_right != nullptr) y = y->_M_right;
        x = y;
    } else {
        node *y = x->_M_parent;
        while (x == y->_M_left) {
            x = y;
            y = y->_M_parent;
        }
        x = y;
    }
    return x;
}

void rotate_left(node *x, node *&root) noexcept {
    node *y = x->_M_right;
    x->_M_right = y->_M_left;
    if (y->_M_left != nullptr) y->_M_left->_M_parent = x;
    y->_M_parent = x->_M_parent;
    if (x == root) root = y;
    else if (x == x->_M_parent->_M_left) x->_M_parent->_M_left = y;
    else x->_M_parent->_M_right = y;
    y->_M_left = x;
    x->_M_parent = y;
}

void rotate_right(node *x, node *&root) noexcept {
    node *y = x->_M_left;
    x->_M_left = y->_M_right;
    if (y->_M_right != nullptr) y->_M_right->_M_parent = x;
    y->_M_parent = x->_M_parent;
    if (x == root) root = y;
    else if (x == x->_M_parent->_M_right) x->_M_parent->_M_right = y;
    else x->_M_parent->_M_left = y;
    y->_M_right = x;
    x->_M_parent = y;
}

node *minimum(node *x) noexcept {
    while (x->_M_left != nullptr) x = x->_M_left;
    return x;
}

node *maximum(node *x) noexcept {
    while (x->_M_right != nullptr) x = x->_M_right;
    return x;
}

} // namespace

_Rb_tree_node_base *_Rb_tree_increment(_Rb_tree_node_base *x) throw() {
    return increment(x);
}

const _Rb_tree_node_base *_Rb_tree_increment(const _Rb_tree_node_base *x) throw() {
    return increment(const_cast<node *>(x));
}

_Rb_tree_node_base *_Rb_tree_decrement(_Rb_tree_node_base *x) throw() {
    return decrement(x);
}

const _Rb_tree_node_base *_Rb_tree_decrement(const _Rb_tree_node_base *x) throw() {
    return decrement(const_cast<node *>(x));
}

void _Rb_tree_insert_and_rebalance(const bool insert_left, _Rb_tree_node_base *x,
                                   _Rb_tree_node_base *p, _Rb_tree_node_base &header) throw() {
    node *&root = header._M_parent;

    x->_M_parent = p;
    x->_M_left = nullptr;
    x->_M_right = nullptr;
    x->_M_color = _S_red;

    // Link x in and keep leftmost/rightmost current
    if (insert_left) {
        p->_M_left = x;             // also makes leftmost = x when p == &header
        if (p == &header) {
            header._M_parent = x;
            header._M_right = x;
        } else if (p == header._M_left) {
            header._M_left = x;
        }
    } else {
        p->_M_right = x;
        if (p == header._M_right) header._M_right = x;
    }

    // Restore the red-black properties
    while (x != root && x->_M_parent->_M_color == _S_red) {
        node *const xpp = x->_M_parent->_M_parent;
        if (x->_M_parent == xpp->_M_left) {
            node *const y = xpp->_M_right;
            if (y != nullptr && y->_M_color == _S_red) {
                x->_M_parent->_M_color = _S_black;
                y->_M_color = _S_black;
                xpp->_M_color = _S_red;
                x = xpp;
            } else {
                if (x == x->_M_parent->_M_right) {
                    x = x->_M_parent;
                    rotate_left(x, root);
                }
                x->_M_parent->_M_color = _S_black;
                xpp->_M_color = _S_red;
                rotate_right(xpp, root);
            }
        } else {
            node *const y = xpp->_M_left;
            if (y != nullptr && y->_M_color == _S_red) {
                x->_M_parent->_M_color = _S_black;
                y->_M_color = _S_black;
                xpp->_M_color = _S_red;
                x = xpp;
            } else {
                if (x == x->_M_parent->_M_left) {
                    x = x->_M_parent;
                    rotate_right(x, root);
                }
                x->_M_parent->_M_color = _S_black;
                xpp->_M_color = _S_red;
                rotate_left(xpp, root);
            }
        }
    }
    root->_M_color = _S_black;
}

_Rb_tree_node_base *_Rb_tree_rebalance_for_erase(_Rb_tree_node_base *const z,
                                                 _Rb_tree_node_base &header) throw() {
    node *&root = header._M_parent;
    node *&leftmost = header._M_left;
    node *&rightmost = header._M_right;
    node *y = z;
    node *x = nullptr;
    node *x_parent = nullptr;

    if (y->_M_left == nullptr) {
        x = y->_M_right;            // may be null
    } else if (y->_M_right == nullptr) {
        x = y->_M_left;             // not null
    } else {
        // z has two children: y = successor, x = y's right child (may be null)
        y = y->_M_right;
        while (y->_M_left != nullptr) y = y->_M_left;
        x = y->_M_right;
    }

    if (y != z) {
        // Put y in z's place
        z->_M_left->_M_parent = y;
        y->_M_left = z->_M_left;
        if (y != z->_M_right) {
            x_parent = y->_M_parent;
            if (x) x->_M_parent = y->_M_parent;
            y->_M_parent->_M_left = x;      // y was a left child
            y->_M_right = z->_M_right;
            z->_M_right->_M_parent = y;
        } else {
            x_parent = y;
        }
        if (root == z) root = y;
        else if (z->_M_parent->_M_left == z) z->_M_parent->_M_left = y;
        else z->_M_parent->_M_right = y;
        y->_M_parent = z->_M_parent;
        _Rb_tree_color c = y->_M_color;
        y->_M_color = z->_M_color;
        z->_M_color = c;
        y = z;                      // y is the node actually removed
    } else {
        x_parent = y->_M_parent;
        if (x) x->_M_parent = y->_M_parent;
        if (root == z) root = x;
        else if (z->_M_parent->_M_left == z) z->_M_parent->_M_left = x;
        else z->_M_parent->_M_right = x;
        if (leftmost == z) leftmost = (z->_M_right == nullptr) ? z->_M_parent : minimum(x);
        if (rightmost == z) rightmost = (z->_M_left == nullptr) ? z->_M_parent : maximum(x);
    }

    if (y->_M_color != _S_red) {
        while (x != root && (x == nullptr || x->_M_color == _S_black)) {
            if (x == x_parent->_M_left) {
                node *w = x_parent->_M_right;
                if (w->_M_color == _S_red) {
                    w->_M_color = _S_black;
                    x_parent->_M_color = _S_red;
                    rotate_left(x_parent, root);
                    w = x_parent->_M_right;
                }
                if ((w->_M_left == nullptr || w->_M_left->_M_color == _S_black) &&
                    (w->_M_right == nullptr || w->_M_right->_M_color == _S_black)) {
                    w->_M_color = _S_red;
                    x = x_parent;
                    x_parent = x_parent->_M_parent;
                } else {
                    if (w->_M_right == nullptr || w->_M_right->_M_color == _S_black) {
                        w->_M_left->_M_color = _S_black;
                        w->_M_color = _S_red;
                        rotate_right(w, root);
                        w = x_parent->_M_right;
                    }
                    w->_M_color = x_parent->_M_color;
                    x_parent->_M_color = _S_black;
                    if (w->_M_right) w->_M_right->_M_color = _S_black;
                    rotate_left(x_parent, root);
                    break;
                }
            } else {
                node *w = x_parent->_M_left;
                if (w->_M_color == _S_red) {
                    w->_M_color = _S_black;
                    x_parent->_M_color = _S_red;
                    rotate_right(x_parent, root);
                    w = x_parent->_M_left;
                }
                if ((w->_M_right == nullptr || w->_M_right->_M_color == _S_black) &&
                    (w->_M_left == nullptr || w->_M_left->_M_color == _S_black)) {
                    w->_M_color = _S_red;
                    x = x_parent;
                    x_parent = x_parent->_M_parent;
                } else {
                    if (w->_M_left == nullptr || w->_M_left->_M_color == _S_black) {
                        w->_M_right->_M_color = _S_black;
                        w->_M_color = _S_red;
                        rotate_left(w, root);
                        w = x_parent->_M_left;
                    }
                    w->_M_color = x_parent->_M_color;
                    x_parent->_M_color = _S_black;
                    if (w->_M_left) w->_M_left->_M_color = _S_black;
                    rotate_right(x_parent, root);
                    break;
                }
            }
        }
        if (x) x->_M_color = _S_black;
    }
    return y;
}

unsigned int _Rb_tree_black_count(const _Rb_tree_node_base *n, const _Rb_tree_node_base *root) throw() {
    if (n == nullptr) return 0;
    unsigned int sum = 0;
    for (;;) {
        if (n->_M_color == _S_black) ++sum;
        if (n == root) break;
        n = n->_M_parent;
    }
    return sum;
}

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std
