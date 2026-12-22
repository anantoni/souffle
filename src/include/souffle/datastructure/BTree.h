/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2013, 2015, Oracle and/or its affiliates. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BTree.h
 *
 * An implementation of a generic B-tree data structure including
 * interfaces for utilizing instances as set or multiset containers.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

#include "souffle/datastructure/BTreeCount.h"
#include "souffle/datastructure/BTreeSizeProf.h"
#include "souffle/datastructure/BTreeUtil.h"
#include "souffle/utility/CacheUtil.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/ParallelUtil.h"
#include "souffle/utility/Reaper.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <functional>
#include <iterator>
#include <cstdlib>
#include <string>
#include <tuple>
#include <type_traits>
#include <typeinfo>
#include <vector>

namespace souffle {

namespace detail {

/**
 * The actual implementation of a b-tree data structure.
 *
 * @tparam Key             .. the element type to be stored in this tree
 * @tparam Comparator     .. a class defining an order on the stored elements
 * @tparam Allocator     .. utilized for allocating memory for required nodes
 * @tparam blockSize    .. determines the number of bytes/block utilized by leaf nodes
 * @tparam SearchStrategy .. enables switching between linear, binary or any other search strategy
 * @tparam isSet        .. true = set, false = multiset
 */
template <typename Key, typename Comparator,
        typename Allocator,  // is ignored so far - TODO: add support
        unsigned blockSize, typename SearchStrategy, bool isSet, typename WeakComparator = Comparator,
        typename Updater = detail::updater<Key>>
class btree {
public:
    class iterator;
    using const_iterator = iterator;

    using key_type = Key;
    using element_type = Key;
    using chunk = range<iterator>;

    /** True if bulkLoad() may be used: a set whose order is the order of its keys' identity. */
    static constexpr bool bulk_loadable = isSet && std::is_same<Comparator, WeakComparator>::value;

protected:
    /* ------------- static utilities ----------------- */

    const static SearchStrategy search;

    /* ---------- comparison utilities ---------------- */

    mutable Comparator comp;

    bool less(const Key& a, const Key& b) const {
        return comp.less(a, b);
    }

    bool equal(const Key& a, const Key& b) const {
        return comp.equal(a, b);
    }

    mutable WeakComparator weak_comp;

    bool weak_less(const Key& a, const Key& b) const {
        return weak_comp.less(a, b);
    }

    bool weak_equal(const Key& a, const Key& b) const {
        return weak_comp.equal(a, b);
    }

    /* -------------- updater utilities ------------- */

    mutable Updater upd;
    bool update(Key& old_k, const Key& new_k) {
        return upd.update(old_k, new_k);
    }

    /* -------------- the node type ----------------- */

    using size_type = std::size_t;
    using field_index_type = uint8_t;
    using lock_type = OptimisticReadWriteLock;

    struct node;

    /**
     * The base type of all node types containing essential
     * book-keeping information.
     */
    struct base {
#ifdef IS_PARALLEL

        // the parent node
        node* volatile parent;

        // a lock for synchronizing parallel operations on this node
        lock_type lock;

        // the number of keys in this node
        volatile size_type numElements;

        // the position in the parent node
        volatile field_index_type position;
#else
        // the parent node
        node* parent;

        // the number of keys in this node
        size_type numElements;

        // the position in the parent node
        field_index_type position;
#endif

        // a flag indicating whether this is a inner node or not
        const bool inner;

        /**
         * A simple constructor for nodes
         */
        base(bool inner) : parent(nullptr), numElements(0), position(0), inner(inner) {}

        bool isLeaf() const {
            return !inner;
        }

        bool isInner() const {
            return inner;
        }

        node* getParent() const {
            return parent;
        }

        field_index_type getPositionInParent() const {
            return position;
        }

        size_type getNumElements() const {
            return numElements;
        }
    };

    struct inner_node;

    /**
     * The actual, generic node implementation covering the operations
     * for both, inner and leaf nodes.
     */
    struct node : public base {
        /**
         * The number of keys/node desired by the user.
         */
        static constexpr std::size_t desiredNumKeys =
                ((blockSize > sizeof(base)) ? blockSize - sizeof(base) : 0) / sizeof(Key);

        /**
         * The actual number of keys/node corrected by functional requirements.
         */
        static constexpr std::size_t maxKeys = (desiredNumKeys > 3) ? desiredNumKeys : 3;

        // the keys stored in this node
        Key keys[maxKeys];

        // a simple constructor
        node(bool inner) : base(inner) {}

        /**
         * A deep-copy operation creating a clone of this node.
         */
        node* clone() const {
            // create a clone of this node
            node* res = (this->isInner()) ? static_cast<node*>(new inner_node())
                                          : static_cast<node*>(new leaf_node());

            // copy basic fields
            res->position = this->position;
            res->numElements = this->numElements;

            for (size_type i = 0; i < this->numElements; ++i) {
                res->keys[i] = this->keys[i];
            }

            // if this is a leaf we are done
            if (this->isLeaf()) {
                return res;
            }

            // copy child nodes recursively
            auto* ires = (inner_node*)res;
            for (size_type i = 0; i <= this->numElements; ++i) {
                ires->children[i] = this->getChild(i)->clone();
                ires->children[i]->parent = res;
            }

            // that's it
            return res;
        }

        /**
         * A utility function providing a reference to this node as
         * an inner node.
         */
        inner_node& asInnerNode() {
            assert(this->inner && "Invalid cast!");
            return *static_cast<inner_node*>(this);
        }

        /**
         * A utility function providing a reference to this node as
         * a const inner node.
         */
        const inner_node& asInnerNode() const {
            assert(this->inner && "Invalid cast!");
            return *static_cast<const inner_node*>(this);
        }

        /**
         * Computes the number of nested levels of the tree rooted
         * by this node.
         */
        size_type getDepth() const {
            if (this->isLeaf()) {
                return 1;
            }
            return getChild(0)->getDepth() + 1;
        }

        /**
         * Counts the number of nodes contained in the sub-tree rooted
         * by this node.
         */
        size_type countNodes() const {
            if (this->isLeaf()) {
                return 1;
            }
            size_type sum = 1;
            for (unsigned i = 0; i <= this->numElements; ++i) {
                sum += getChild(i)->countNodes();
            }
            return sum;
        }

        /**
         * Counts the number of entries contained in the sub-tree rooted
         * by this node.
         */
        size_type countEntries() const {
            if (this->isLeaf()) {
                return this->numElements;
            }
            size_type sum = this->numElements;
            for (unsigned i = 0; i <= this->numElements; ++i) {
                sum += getChild(i)->countEntries();
            }
            return sum;
        }

        /**
         * Determines the amount of memory used by the sub-tree rooted
         * by this node.
         */
        size_type getMemoryUsage() const {
            if (this->isLeaf()) {
                return sizeof(leaf_node);
            }
            size_type res = sizeof(inner_node);
            for (unsigned i = 0; i <= this->numElements; ++i) {
                res += getChild(i)->getMemoryUsage();
            }
            return res;
        }

        /**
         * Obtains a pointer to the array of child-pointers
         * of this node -- if it is an inner node.
         */
        node** getChildren() {
            return asInnerNode().children;
        }

        /**
         * Obtains a pointer to the array of const child-pointers
         * of this node -- if it is an inner node.
         */
        node* const* getChildren() const {
            return asInnerNode().children;
        }

        /**
         * Obtains a reference to the child of the given index.
         */
        node* getChild(size_type s) const {
            return asInnerNode().children[s];
        }

        /**
         * Checks whether this node is empty -- can happen due to biased insertion.
         */
        bool isEmpty() const {
            return this->numElements == 0;
        }

        /**
         * Checks whether this node is full.
         */
        bool isFull() const {
            return this->numElements == maxKeys;
        }

        /**
         * Obtains the point at which full nodes should be split.
         * Conventional b-trees always split in half. However, in cases
         * where in-order insertions are frequent, a split assigning
         * larger portions to the right fragment provide higher performance
         * and a better node-filling rate.
         */
        int getSplitPoint(int /*unused*/) {
            return static_cast<int>(std::min(3 * maxKeys / 4, maxKeys - 2));
        }

        /**
         * Splits this node.
         *
         * @param root .. a pointer to the root-pointer of the enclosing b-tree
         *                 (might have to be updated if the root-node needs to be split)
         * @param idx  .. the position of the insert causing the split
         */
#ifdef IS_PARALLEL
        void split(node** root, lock_type& root_lock, int idx, std::vector<node*>& locked_nodes) {
            assert(this->lock.is_write_locked());
            assert(!this->parent || this->parent->lock.is_write_locked());
            assert((this->parent != nullptr) || root_lock.is_write_locked());
            assert(this->isLeaf() || souffle::contains(locked_nodes, this));
            assert(!this->parent || souffle::contains(locked_nodes, const_cast<node*>(this->parent)));
#else
        void split(node** root, lock_type& root_lock, int idx) {
#endif
            assert(this->numElements == maxKeys);

            // get middle element
            int split_point = getSplitPoint(idx);

            // create a new sibling node
            node* sibling = (this->inner) ? static_cast<node*>(new inner_node())
                                          : static_cast<node*>(new leaf_node());

#ifdef IS_PARALLEL
            // lock sibling
            sibling->lock.start_write();
            locked_nodes.push_back(sibling);
#endif

            // move data over to the new node
            for (unsigned i = split_point + 1, j = 0; i < maxKeys; ++i, ++j) {
                sibling->keys[j] = keys[i];
            }

            // move child pointers
            if (this->inner) {
                // move pointers to sibling
                auto* other = static_cast<inner_node*>(sibling);
                for (unsigned i = split_point + 1, j = 0; i <= maxKeys; ++i, ++j) {
                    other->children[j] = getChildren()[i];
                    other->children[j]->parent = other;
                    other->children[j]->position = static_cast<field_index_type>(j);
                }
            }

            // update number of elements
            this->numElements = split_point;
            sibling->numElements = maxKeys - split_point - 1;

            // update parent
#ifdef IS_PARALLEL
            grow_parent(root, root_lock, sibling, locked_nodes);
#else
            grow_parent(root, root_lock, sibling);
#endif
        }

        /**
         * Moves keys from this node to one of its siblings or splits
         * this node to make some space for the insertion of an element at
         * position idx.
         *
         * Returns the number of elements moved to the left side, 0 in case
         * of a split. The number of moved elements will be <= the given idx.
         *
         * @param root .. the root node of the b-tree being part of
         * @param idx  .. the position of the insert triggering this operation
         */
        // TODO: remove root_lock ... no longer needed
#ifdef IS_PARALLEL
        int rebalance_or_split(node** root, lock_type& root_lock, int idx, std::vector<node*>& locked_nodes) {
            assert(this->lock.is_write_locked());
            assert(!this->parent || this->parent->lock.is_write_locked());
            assert((this->parent != nullptr) || root_lock.is_write_locked());
            assert(this->isLeaf() || souffle::contains(locked_nodes, this));
            assert(!this->parent || souffle::contains(locked_nodes, const_cast<node*>(this->parent)));
#else
        int rebalance_or_split(node** root, lock_type& root_lock, int idx) {
#endif

            // this node is full ... and needs some space
            assert(this->numElements == maxKeys);

            // get snap-shot of parent
            auto parent = this->parent;
            auto pos = this->position;

            // Option A) re-balance data
            if (parent && pos > 0) {
                node* left = parent->getChild(pos - 1);

#ifdef IS_PARALLEL
                // lock access to left sibling
                if (!left->lock.try_start_write()) {
                    // left node is currently updated => skip balancing and split
                    split(root, root_lock, idx, locked_nodes);
                    return 0;
                }
#endif

                // compute number of elements to be movable to left
                //    space available in left vs. insertion index
                size_type num = static_cast<size_type>(
                        std::min<int>(static_cast<int>(maxKeys - left->numElements), idx));

                // if there are elements to move ..
                if (num > 0) {
                    Key* splitter = &(parent->keys[this->position - 1]);

                    // .. move keys to left node
                    left->keys[left->numElements] = *splitter;
                    for (size_type i = 0; i < num - 1; ++i) {
                        left->keys[left->numElements + 1 + i] = keys[i];
                    }
                    *splitter = keys[num - 1];

                    // shift keys in this node to the left
                    for (size_type i = 0; i < this->numElements - num; ++i) {
                        keys[i] = keys[i + num];
                    }

                    // .. and children if necessary
                    if (this->isInner()) {
                        auto* ileft = static_cast<inner_node*>(left);
                        auto* iright = static_cast<inner_node*>(this);

                        // move children
                        for (field_index_type i = 0; i < num; ++i) {
                            ileft->children[left->numElements + i + 1] = iright->children[i];
                        }

                        // update moved children
                        for (size_type i = 0; i < num; ++i) {
                            iright->children[i]->parent = ileft;
                            iright->children[i]->position =
                                    static_cast<field_index_type>(left->numElements + i) + 1;
                        }

                        // shift child-pointer to the left
                        for (size_type i = 0; i < this->numElements - num + 1; ++i) {
                            iright->children[i] = iright->children[i + num];
                        }

                        // update position of children
                        for (size_type i = 0; i < this->numElements - num + 1; ++i) {
                            iright->children[i]->position = static_cast<field_index_type>(i);
                        }
                    }

                    // update node sizes
                    left->numElements += num;
                    this->numElements -= num;

#ifdef IS_PARALLEL
                    left->lock.end_write();
#endif

                    // done
                    return static_cast<int>(num);
                }

#ifdef IS_PARALLEL
                left->lock.abort_write();
#endif
            }

            // Option B) split node
#ifdef IS_PARALLEL
            split(root, root_lock, idx, locked_nodes);
#else
            split(root, root_lock, idx);
#endif
            return 0;  // = no re-balancing
        }

    private:
        /**
         * Inserts a new sibling into the parent of this node utilizing
         * the last key of this node as a separation key. (for internal
         * use only)
         *
         * @param root .. a pointer to the root-pointer of the containing tree
         * @param sibling .. the new right-sibling to be add to the parent node
         */
#ifdef IS_PARALLEL
        void grow_parent(node** root, lock_type& root_lock, node* sibling, std::vector<node*>& locked_nodes) {
            assert(this->lock.is_write_locked());
            assert(!this->parent || this->parent->lock.is_write_locked());
            assert((this->parent != nullptr) || root_lock.is_write_locked());
            assert(this->isLeaf() || souffle::contains(locked_nodes, this));
            assert(!this->parent || souffle::contains(locked_nodes, const_cast<node*>(this->parent)));
#else
        void grow_parent(node** root, lock_type& root_lock, node* sibling) {
#endif

            if (this->parent == nullptr) {
                assert(*root == this);

                // create a new root node
                auto* new_root = new inner_node();
                new_root->numElements = 1;
                new_root->keys[0] = keys[this->numElements];

                new_root->children[0] = this;
                new_root->children[1] = sibling;

                // link this and the sibling node to new root
                this->parent = new_root;
                sibling->parent = new_root;
                sibling->position = 1;

                // switch root node
                *root = new_root;

            } else {
                // insert new element in parent element
                auto parent = this->parent;
                auto pos = this->position;

#ifdef IS_PARALLEL
                parent->insert_inner(
                        root, root_lock, pos, this, keys[this->numElements], sibling, locked_nodes);
#else
                parent->insert_inner(root, root_lock, pos, this, keys[this->numElements], sibling);
#endif
            }
        }

        /**
         * Inserts a new element into an inner node (for internal use only).
         *
         * @param root .. a pointer to the root-pointer of the containing tree
         * @param pos  .. the position to insert the new key
         * @param key  .. the key to insert
         * @param newNode .. the new right-child of the inserted key
         */
#ifdef IS_PARALLEL
        void insert_inner(node** root, lock_type& root_lock, unsigned pos, node* predecessor, const Key& key,
                node* newNode, std::vector<node*>& locked_nodes) {
            assert(this->lock.is_write_locked());
            assert(souffle::contains(locked_nodes, this));
#else
        void insert_inner(node** root, lock_type& root_lock, unsigned pos, node* predecessor, const Key& key,
                node* newNode) {
#endif

            // check capacity
            if (this->numElements >= maxKeys) {
#ifdef IS_PARALLEL
                assert(!this->parent || this->parent->lock.is_write_locked());
                assert((this->parent) || root_lock.is_write_locked());
                assert(!this->parent || souffle::contains(locked_nodes, const_cast<node*>(this->parent)));
#endif

                // split this node
#ifdef IS_PARALLEL
                pos -= rebalance_or_split(root, root_lock, pos, locked_nodes);
#else
                pos -= rebalance_or_split(root, root_lock, pos);
#endif

                // complete insertion within new sibling if necessary
                if (pos > this->numElements) {
                    // correct position
                    pos = pos - static_cast<unsigned int>(this->numElements) - 1;

                    // get new sibling
                    auto other = this->parent->getChild(this->position + 1);

#ifdef IS_PARALLEL
                    // make sure other side is write locked
                    assert(other->lock.is_write_locked());
                    assert(souffle::contains(locked_nodes, other));

                    // search for new position (since other may have been altered in the meanwhile)
                    size_type i = 0;
                    for (; i <= other->numElements; ++i) {
                        if (other->getChild(i) == predecessor) {
                            break;
                        }
                    }

                    pos = (i > static_cast<unsigned>(other->numElements)) ? 0 : static_cast<unsigned>(i);
                    other->insert_inner(root, root_lock, pos, predecessor, key, newNode, locked_nodes);
#else
                    other->insert_inner(root, root_lock, pos, predecessor, key, newNode);
#endif
                    return;
                }
            }

            // move bigger keys one forward
            for (int i = static_cast<int>(this->numElements) - 1; i >= (int)pos; --i) {
                keys[i + 1] = keys[i];
                getChildren()[i + 2] = getChildren()[i + 1];
                ++getChildren()[i + 2]->position;
            }

            // ensure proper position
            assert(getChild(pos) == predecessor);

            // insert new element
            keys[pos] = key;
            getChildren()[pos + 1] = newNode;
            newNode->parent = this;
            newNode->position = static_cast<field_index_type>(pos) + 1;
            ++this->numElements;
        }

    public:
        /**
         * Prints a textual representation of this tree to the given output stream.
         * This feature is mainly intended for debugging and tuning purposes.
         *
         * @see btree::printTree
         */
        void printTree(std::ostream& out, const std::string& prefix) const {
            // print the header
            out << prefix << "@" << this << "[" << ((int)(this->position)) << "] - "
                << (this->inner ? "i" : "") << "node : " << this->numElements << "/" << maxKeys << " [";

            // print the keys
            for (unsigned i = 0; i < this->numElements; i++) {
                out << keys[i];
                if (i != this->numElements - 1) {
                    out << ",";
                }
            }
            out << "]";

            // print references to children
            if (this->inner) {
                out << " - [";
                for (unsigned i = 0; i <= this->numElements; i++) {
                    out << getChildren()[i];
                    if (i != this->numElements) {
                        out << ",";
                    }
                }
                out << "]";
            }

#ifdef IS_PARALLEL
            // print the lock state
            if (this->lock.is_write_locked()) {
                std::cout << " locked";
            }
#endif

            out << "\n";

            // print the children recursively
            if (this->inner) {
                for (unsigned i = 0; i < this->numElements + 1; ++i) {
                    static_cast<const inner_node*>(this)->children[i]->printTree(out, prefix + "    ");
                }
            }
        }

        /**
         * A function decomposing the sub-tree rooted by this node into approximately equally
         * sized chunks. To minimize computational overhead, no strict load balance nor limit
         * on the number of actual chunks is given.
         *
         * @see btree::getChunks()
         *
         * @param res   .. the list of chunks to be extended
         * @param num   .. the number of chunks to be produced
         * @param begin .. the iterator to start the first chunk with
         * @param end   .. the iterator to end the last chunk with
         * @return the handed in list of chunks extended by generated chunks
         */
        std::vector<chunk>& collectChunks(
                std::vector<chunk>& res, size_type num, const iterator& begin, const iterator& end) const {
            assert(num > 0);

            // special case: this node is empty
            if (isEmpty()) {
                if (begin != end) {
                    res.push_back(chunk(begin, end));
                }
                return res;
            }

            // special case: a single chunk is requested
            if (num == 1) {
                res.push_back(chunk(begin, end));
                return res;
            }

            // cut-off
            if (this->isLeaf() || num < (this->numElements + 1)) {
                auto step = this->numElements / num;
                if (step == 0) {
                    step = 1;
                }

                size_type i = 0;

                // the first chunk starts at the begin
                res.push_back(chunk(begin, iterator(this, static_cast<field_index_type>(step) - 1)));

                // split up the main part
                for (i = step - 1; i < this->numElements - step; i += step) {
                    res.push_back(chunk(iterator(this, static_cast<field_index_type>(i)),
                            iterator(this, static_cast<field_index_type>(i + step))));
                }

                // the last chunk runs to the end
                res.push_back(chunk(iterator(this, static_cast<field_index_type>(i)), end));

                // done
                return res;
            }

            // else: collect chunks of sub-set elements

            auto part = num / (this->numElements + 1);
            assert(part > 0);
            getChild(0)->collectChunks(res, part, begin, iterator(this, 0));
            for (size_type i = 1; i < this->numElements; i++) {
                getChild(i)->collectChunks(res, part, iterator(this, static_cast<field_index_type>(i - 1)),
                        iterator(this, static_cast<field_index_type>(i)));
            }
            getChild(this->numElements)
                    ->collectChunks(res, num - (part * this->numElements),
                            iterator(this, static_cast<field_index_type>(this->numElements) - 1), end);

            // done
            return res;
        }

        /**
         * A function to verify the consistency of this node.
         *
         * @param root ... a reference to the root of the enclosing tree.
         * @return true if valid, false otherwise
         */
        template <typename Comp>
        bool check(Comp& comp, const node* root) const {
            bool valid = true;

            // check fill-state
            if (this->numElements > maxKeys) {
                std::cout << "Node with " << this->numElements << "/" << maxKeys << " encountered!\n";
                valid = false;
            }

            // check root state
            if (root == this) {
                if (this->parent != nullptr) {
                    std::cout << "Root not properly linked!\n";
                    valid = false;
                }
            } else {
                // check parent relation
                if (!this->parent) {
                    std::cout << "Invalid null-parent!\n";
                    valid = false;
                } else {
                    if (this->parent->getChildren()[this->position] != this) {
                        std::cout << "Parent reference invalid!\n";
                        std::cout << "   Node:     " << this << "\n";
                        std::cout << "   Parent:   " << this->parent << "\n";
                        std::cout << "   Position: " << ((int)this->position) << "\n";
                        valid = false;
                    }

                    // check parent key
                    if (valid && this->position != 0 &&
                            !(comp(this->parent->keys[this->position - 1], keys[0]) < ((isSet) ? 0 : 1))) {
                        std::cout << "Left parent key not lower bound!\n";
                        std::cout << "   Node:     " << this << "\n";
                        std::cout << "   Parent:   " << this->parent << "\n";
                        std::cout << "   Position: " << ((int)this->position) << "\n";
                        std::cout << "   Key:   " << (this->parent->keys[this->position]) << "\n";
                        std::cout << "   Lower: " << (keys[0]) << "\n";
                        valid = false;
                    }

                    // check parent key
                    if (valid && this->position != this->parent->numElements &&
                            !(comp(keys[this->numElements - 1], this->parent->keys[this->position]) <
                                    ((isSet) ? 0 : 1))) {
                        std::cout << "Right parent key not lower bound!\n";
                        std::cout << "   Node:     " << this << "\n";
                        std::cout << "   Parent:   " << this->parent << "\n";
                        std::cout << "   Position: " << ((int)this->position) << "\n";
                        std::cout << "   Key:   " << (this->parent->keys[this->position]) << "\n";
                        std::cout << "   Upper: " << (keys[0]) << "\n";
                        valid = false;
                    }
                }
            }

            // check element order
            if (this->numElements > 0) {
                for (unsigned i = 0; i < this->numElements - 1; i++) {
                    if (valid && !(comp(keys[i], keys[i + 1]) < ((isSet) ? 0 : 1))) {
                        std::cout << "Element order invalid!\n";
                        std::cout << " @" << this << " key " << i << " is " << keys[i] << " vs "
                                  << keys[i + 1] << "\n";
                        valid = false;
                    }
                }
            }

            // check state of sub-nodes
            if (this->inner) {
                for (unsigned i = 0; i <= this->numElements; i++) {
                    valid &= getChildren()[i]->check(comp, root);
                }
            }

            return valid;
        }
    };  // namespace detail

    /**
     * The data type representing inner nodes of the b-tree. It extends
     * the generic implementation of a node by the storage locations
     * of child pointers.
     */
    struct inner_node : public node {
        // references to child nodes owned by this node
        node* children[node::maxKeys + 1];

        // a simple default constructor initializing member fields
        inner_node() : node(true) {}

        // clear up child nodes recursively
        ~inner_node() {
            for (unsigned i = 0; i <= this->numElements; ++i) {
                if (children[i] != nullptr) {
                    if (children[i]->isLeaf()) {
                        delete static_cast<leaf_node*>(children[i]);
                    } else {
                        delete static_cast<inner_node*>(children[i]);
                    }
                }
            }
        }
    };

    /**
     * The data type representing leaf nodes of the b-tree. It does not
     * add any capabilities to the generic node type.
     */
    struct leaf_node : public node {
        // a simple default constructor initializing member fields
        leaf_node() : node(false) {}
    };

    // ------------------- iterators ------------------------

public:
    /**
     * The iterator type to be utilized for scanning through btree instances.
     */
    class iterator {
        friend class btree;

        // a pointer to the node currently referred to
        node const* cur;

        // the index of the element currently addressed within the referenced node
        field_index_type pos = 0;

    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Key;
        using difference_type = ptrdiff_t;
        using pointer = value_type*;
        using reference = value_type&;

        // default constructor -- creating an end-iterator
        iterator() : cur(nullptr) {}

        // creates an iterator referencing a specific element within a given node
        iterator(node const* cur, field_index_type pos) : cur(cur), pos(pos) {}

        // a copy constructor
        iterator(const iterator& other) : cur(other.cur), pos(other.pos) {}

        // an assignment operator
        iterator& operator=(const iterator& other) {
            cur = other.cur;
            pos = other.pos;
            return *this;
        }

        // the equality operator as required by the iterator concept
        bool operator==(const iterator& other) const {
            return cur == other.cur && pos == other.pos;
        }

        // the not-equality operator as required by the iterator concept
        bool operator!=(const iterator& other) const {
            return !(*this == other);
        }

        // the deref operator as required by the iterator concept
        const Key& operator*() const {
            return cur->keys[pos];
        }

        // the increment operator as required by the iterator concept
        iterator& operator++() {
            // the quick mode -- if in a leaf and there are elements left
            if (cur->isLeaf() && ++pos < cur->getNumElements()) {
                return *this;
            }

            // otherwise it is a bit more tricky

            // A) currently in an inner node => go to the left-most child
            if (cur->isInner()) {
                cur = cur->getChildren()[pos + 1];
                while (!cur->isLeaf()) {
                    cur = cur->getChildren()[0];
                }
                pos = 0;

                // nodes may be empty due to biased insertion
                if (!cur->isEmpty()) {
                    return *this;
                }
            }

            // B) we are at the right-most element of a leaf => go to next inner node
            assert(cur->isLeaf());
            assert(pos == cur->getNumElements());

            while (cur != nullptr && pos == cur->getNumElements()) {
                pos = cur->getPositionInParent();
                cur = cur->getParent();
            }
            return *this;
        }

        // prints a textual representation of this iterator to the given stream (mainly for debugging)
        void print(std::ostream& out = std::cout) const {
            out << cur << "[" << (int)pos << "]";
        }
    };

    /**
     * A collection of operation hints speeding up some of the involved operations
     * by exploiting temporal locality.
     */
    template <unsigned size = 1>
    struct btree_operation_hints {
        using node_cache = LRUCache<node*, size>;

        // the node where the last insertion terminated
        node_cache last_insert;

        // the node where the last find-operation terminated
        node_cache last_find_end;

        // the node where the last lower-bound operation terminated
        node_cache last_lower_bound_end;

        // the node where the last upper-bound operation terminated
        node_cache last_upper_bound_end;

        // the tree whose new elements are counted in `pending`: inserts with these hints count here,
        // and the total goes to that tree's count once (flushCount(), at the latest when the hints
        // are destroyed). Like the node caches, hints must not span a clear() or swap() of the tree.
        btree* counted = nullptr;
        size_type pending = 0;

        // containsFinger(): the position, in the node of last_find_end, where the last finger
        // search ended (the key found, or the key before the insertion point)
        unsigned finger_pos = ~0u;

        // default constructor
        btree_operation_hints() = default;

        // a copy takes the node caches, not the pending count
        btree_operation_hints(const btree_operation_hints& o)
                : last_insert(o.last_insert), last_find_end(o.last_find_end),
                  last_lower_bound_end(o.last_lower_bound_end), last_upper_bound_end(o.last_upper_bound_end) {}

        // a move takes the pending count too
        btree_operation_hints(btree_operation_hints&& o) noexcept
                : last_insert(o.last_insert), last_find_end(o.last_find_end),
                  last_lower_bound_end(o.last_lower_bound_end), last_upper_bound_end(o.last_upper_bound_end),
                  counted(o.counted), pending(o.pending) {
            o.pending = 0;
        }

        btree_operation_hints& operator=(const btree_operation_hints& o) {
            if (this != &o) {
                flushCount();
                last_insert = o.last_insert;
                last_find_end = o.last_find_end;
                last_lower_bound_end = o.last_lower_bound_end;
                last_upper_bound_end = o.last_upper_bound_end;
            }
            return *this;
        }

        btree_operation_hints& operator=(btree_operation_hints&& o) noexcept {
            if (this != &o) {
                flushCount();
                last_insert = o.last_insert;
                last_find_end = o.last_find_end;
                last_lower_bound_end = o.last_lower_bound_end;
                last_upper_bound_end = o.last_upper_bound_end;
                counted = o.counted;
                pending = o.pending;
                o.pending = 0;
            }
            return *this;
        }

        ~btree_operation_hints() {
            flushCount();
        }

        // records one new element of tree t
        void countNew(btree* t) {
            if (counted != t) {
                flushCount();
                counted = t;
            }
            ++pending;
        }

        // adds the pending count to its tree (or to the thread's active CountBatch)
        void flushCount() {
            if (pending != 0 && counted != nullptr) {
                ::souffle::CountBatch::add(counted->count, pending);
                pending = 0;
            }
        }

        // resets all hints (to be triggered e.g. when deleting nodes)
        void clear() {
            last_insert.clear(nullptr);
            last_find_end.clear(nullptr);
            last_lower_bound_end.clear(nullptr);
            last_upper_bound_end.clear(nullptr);
        }
    };

    using operation_hints = btree_operation_hints<1>;

protected:
#ifdef IS_PARALLEL
    // a pointer to the root node of this tree
    node* volatile root;

    // a lock to synchronize update operations on the root pointer
    lock_type root_lock;
#else
    // a pointer to the root node of this tree
    node* root;

    // required to not duplicate too much code
    lock_type root_lock;
#endif

    // a pointer to the left-most node of this tree (initial note for iteration)
    leaf_node* leftmost;

    // the exact number of elements. Inserts add to their operation hints, which add their total
    // here once (see btree_operation_hints::flushCount()), so concurrent inserters do not share a
    // counter per tuple. A size() read while some hints still hold uncounted inserts would see a
    // partial count; the size check (BTreeCount.h) catches that.
    std::atomic<size_type> count{0};

    /* -------------- operator hint statistics ----------------- */

    // an aggregation of statistical values of the hint utilization
    struct hint_statistics {
        // the counter for insertion operations
        CacheAccessCounter inserts;

        // the counter for contains operations
        CacheAccessCounter contains;

        // the counter for lower_bound operations
        CacheAccessCounter lower_bound;

        // the counter for upper_bound operations
        CacheAccessCounter upper_bound;
    };

    // the hint statistic of this b-tree instance
    mutable hint_statistics hint_stats;

    // nodes of the last tree cleared by clearKeepNodes(), taken by the next bulkLoad(); not copied
    // or moved with the tree (the copy and move constructors start without any)
    std::vector<leaf_node*> spareLeaves;
    std::vector<inner_node*> spareInners;
    // leaves of the last trees cleared by clearKeepNodes() (the spare cap, see clearKeepNodes)
    std::size_t recentLeaves[3] = {0, 0, 0};
    unsigned recentClears = 0;

public:
    // the maximum number of keys stored per node
    static constexpr std::size_t max_keys_per_node = node::maxKeys;

    // -- ctors / dtors --

    // the default constructor creating an empty tree
    btree(Comparator comp = Comparator(), WeakComparator weak_comp = WeakComparator())
            : comp(std::move(comp)), weak_comp(std::move(weak_comp)), root(nullptr), leftmost(nullptr) {}

    // a constructor creating a tree from the given iterator range
    template <typename Iter>
    btree(const Iter& a, const Iter& b) : root(nullptr), leftmost(nullptr) {
        insert(a, b);
    }

    // a move constructor
    btree(btree&& other)
            : comp(other.comp), weak_comp(other.weak_comp), root(other.root), leftmost(other.leftmost),
              count(other.count.load(std::memory_order_relaxed)) {
        other.root = nullptr;
        other.leftmost = nullptr;
        other.count.store(0, std::memory_order_relaxed);
    }

    // a copy constructor
    btree(const btree& set) : comp(set.comp), weak_comp(set.weak_comp), root(nullptr), leftmost(nullptr) {
        // use assignment operator for a deep copy
        *this = set;
    }

protected:
    /**
     * An internal constructor enabling the specific creation of a tree
     * based on internal parameters.
     */
    btree(size_type /* size */, node* root, leaf_node* leftmost) : root(root), leftmost(leftmost) {
        count.store(root ? root->countEntries() : 0, std::memory_order_relaxed);
    }

public:
    // the destructor freeing all contained nodes
    ~btree() {
        clear();
        freeSpares();
    }

    // -- mutators and observers --

    // emptiness check
    bool empty() const {
        return root == nullptr;
    }

    // determines the number of elements in this tree
    size_type size() const {
        SOUFFLE_BTREE_SIZE_PROF(countSize());
    }

    /**
     * Inserts the given key into this tree.
     */
    bool insert(const Key& k) {
        operation_hints hints;
        return insert(k, hints);
    }

    /**
     * Inserts the given key into this tree.
     */
    bool insert(const Key& k, operation_hints& hints) {
        const int r = insertKey(k, hints);
        if (r == 1) {
            hints.countNew(this);
        }
        return r != 0;
    }

    /**
     * Inserts the m keys ks (best in this tree's order) as insert(k, hints) would, and calls
     * onNew(i) for every ks[i] that was inserted. The leaves of up to insertBatchSize keys are
     * located first, with their descents interleaved: each step searches one node of every key and
     * prefetches the child it moves to, so the cache misses of the keys overlap instead of following
     * one another. Each key is then inserted with its located leaf as the insert hint, which
     * insertKey() uses only if that leaf still covers the key under a valid read lease (any other
     * key does the full descent, now mostly through cached nodes). Safe with concurrent inserts.
     */
    static constexpr std::size_t insertBatchSize = 16;

    template <class F>
    void insertBatch(const Key* ks, std::size_t m, operation_hints& hints, F&& onNew) {
        node* leaf[insertBatchSize];
        for (std::size_t s = 0; s < m; s += insertBatchSize) {
            const std::size_t e = std::min(m, s + insertBatchSize);
            locateLeaves(ks + s, e - s, leaf);
            for (std::size_t i = s; i < e; i++) {
                if (leaf[i - s] != nullptr) {
                    hints.last_insert.access(leaf[i - s]);
                }
                if (insert(ks[i], hints)) {
                    onNew(i);
                }
            }
        }
    }

protected:
    /**
     * The leaf each of the m <= insertBatchSize keys ks would be inserted into, or nullptr where a
     * concurrent change was seen (or the key is in an inner node). Descents interleaved, children
     * prefetched; every node is read under a read lease that is validated before its child is used.
     */
    void locateLeaves(const Key* ks, std::size_t m, node** out) {
        node* r = nullptr;
        while (true) {
            auto rl = root_lock.start_read();
            r = root;
            if (root_lock.end_read(rl)) {
                break;
            }
        }
        node* cur[insertBatchSize];
        unsigned char act[insertBatchSize];
        for (std::size_t i = 0; i < m; i++) {
            out[i] = nullptr;
            cur[i] = r;
            act[i] = static_cast<unsigned char>(i);
        }
        std::size_t na = r == nullptr ? 0 : m;
        while (na != 0) {
            std::size_t w = 0;
            for (std::size_t j = 0; j < na; j++) {
                const std::size_t i = act[j];
                node* c = cur[i];
                if (!c->inner) {
                    out[i] = c;
                    continue;
                }
#ifdef IS_PARALLEL
                auto lease = c->lock.start_read();
#endif
                const size_type n = c->numElements;
                if (n > node::maxKeys) {
                    continue;
                }
                auto a = &(c->keys[0]);
                auto b = &(c->keys[n]);
                auto pos = search.lower_bound(ks[i], a, b, weak_comp);
                if (isSet && pos != b && weak_equal(*pos, ks[i])) {
                    continue;
                }
                node* ch = c->getChild(static_cast<size_type>(pos - a));
                if (ch == nullptr) {
                    continue;
                }
#ifdef IS_PARALLEL
                if (!c->lock.validate(lease)) {
                    continue;
                }
#endif
                const char* p = reinterpret_cast<const char*>(ch);
                for (std::size_t off = 0; off < sizeof(leaf_node); off += 64) {
                    __builtin_prefetch(p + off);
                }
                cur[i] = ch;
                act[w++] = static_cast<unsigned char>(i);
            }
            na = w;
        }
    }

public:

protected:
    // the number of elements; with the size check on (BTreeCount.h), checked against a walk
    size_type countSize() const {
        const size_type n = count.load(std::memory_order_relaxed);
        if (::souffle::detail::sizeCheckOn()) {
            checkCount(nullptr, 0);
        }
        return n;
    }

public:
    /**
     * Compares the element count with a walk over all nodes; on a mismatch, reports the
     * relation name and index position given and aborts.
     */
    void checkCount(const char* rel, std::size_t index) const {
        const size_type n = count.load(std::memory_order_relaxed);
        const size_type walk = (root) ? root->countEntries() : 0;
        if (n != walk) {
            ::souffle::detail::sizeCheckFailed(rel, index, this, n, walk);
        }
    }

protected:

    // inserts the given key: 1 if it was not present before, 2 if an equal key was updated
    // (provenance), 0 otherwise. Does not count; insert() does.
    int insertKey(const Key& k, operation_hints& hints) {
#ifdef IS_PARALLEL

        // special handling for inserting first element
        while (root == nullptr) {
            // try obtaining root-lock
            if (!root_lock.try_start_write()) {
                // somebody else was faster => re-check
                continue;
            }

            // check loop condition again
            if (root != nullptr) {
                // somebody else was faster => normal insert
                root_lock.end_write();
                break;
            }

            // create new node
            leftmost = new leaf_node();
            leftmost->numElements = 1;
            leftmost->keys[0] = k;
            root = leftmost;

            // operation complete => we can release the root lock
            root_lock.end_write();

            hints.last_insert.access(leftmost);

            return 1;
        }

        // insert using iterative implementation

        node* cur = nullptr;

        // test last insert hints
        lock_type::Lease cur_lease;

        auto checkHint = [&](node* last_insert) {
            // ignore null pointer
            if (!last_insert) return false;
            // get a read lease on indicated node
            auto hint_lease = last_insert->lock.start_read();
            // check whether it covers the key
            if (!weak_covers(last_insert, k)) return false;
            // and if there was no concurrent modification
            if (!last_insert->lock.validate(hint_lease)) return false;
            // use hinted location
            cur = last_insert;
            // and keep lease
            cur_lease = hint_lease;
            // we found a hit
            return true;
        };

        if (hints.last_insert.any(checkHint)) {
            // register this as a hit
            hint_stats.inserts.addHit();
        } else {
            // register this as a miss
            hint_stats.inserts.addMiss();
        }

        // if there is no valid hint ..
        if (!cur) {
            do {
                // get root - access lock
                auto root_lease = root_lock.start_read();

                // start with root
                cur = root;

                // get lease of the next node to be accessed
                cur_lease = cur->lock.start_read();

                // check validity of root pointer
                if (root_lock.end_read(root_lease)) {
                    break;
                }

            } while (true);
        }

        while (true) {
            // handle inner nodes
            if (cur->inner) {
                auto a = &(cur->keys[0]);
                auto b = &(cur->keys[cur->numElements]);

                auto pos = search.lower_bound(k, a, b, weak_comp);
                auto idx = pos - a;

                // early exit for sets
                if (isSet && pos != b && weak_equal(*pos, k)) {
                    // validate results
                    if (!cur->lock.validate(cur_lease)) {
                        // start over again
                        return insertKey(k, hints);
                    }

                    // update provenance information
                    if (typeid(Comparator) != typeid(WeakComparator)) {
                        if (!cur->lock.try_upgrade_to_write(cur_lease)) {
                            // start again
                            return insertKey(k, hints);
                        }
                        bool updated = update(*pos, k);
                        cur->lock.end_write();
                        return updated ? 2 : 0;
                    }

                    // we found the element => no check of lock necessary
                    return 0;
                }

                // get next pointer
                auto next = cur->getChild(idx);

                // get lease on next level
                auto next_lease = next->lock.start_read();

                // check whether there was a write
                if (!cur->lock.end_read(cur_lease)) {
                    // start over
                    return insertKey(k, hints);
                }

                // go to next
                cur = next;

                // move on lease
                cur_lease = next_lease;

                continue;
            }

            // the rest is for leaf nodes
            assert(!cur->inner);

            // -- insert node in leaf node --

            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);

            auto pos = search.upper_bound(k, a, b, weak_comp);
            auto idx = pos - a;

            // early exit for sets
            if (isSet && pos != a && weak_equal(*(pos - 1), k)) {
                // validate result
                if (!cur->lock.validate(cur_lease)) {
                    // start over again
                    return insertKey(k, hints);
                }

                // update provenance information
                if (typeid(Comparator) != typeid(WeakComparator)) {
                    if (!cur->lock.try_upgrade_to_write(cur_lease)) {
                        // start again
                        return insertKey(k, hints);
                    }
                    bool updated = update(*(pos - 1), k);
                    cur->lock.end_write();
                    return updated ? 2 : 0;
                }

                // we found the element => done
                return 0;
            }

            // upgrade to write-permission
            if (!cur->lock.try_upgrade_to_write(cur_lease)) {
                // something has changed => restart
                hints.last_insert.access(cur);
                return insertKey(k, hints);
            }

            if (cur->numElements >= node::maxKeys) {
                // -- lock parents --
                auto priv = cur;
                auto parent = priv->parent;
                std::vector<node*> parents;
                do {
                    if (parent) {
                        parent->lock.start_write();
                        while (true) {
                            // check whether parent is correct
                            if (parent == priv->parent) {
                                break;
                            }
                            // switch parent
                            parent->lock.abort_write();
                            parent = priv->parent;
                            parent->lock.start_write();
                        }
                    } else {
                        // lock root lock => since cur is root
                        root_lock.start_write();
                    }

                    // record locked node
                    parents.push_back(parent);

                    // stop at "sphere of influence"
                    if (!parent || !parent->isFull()) {
                        break;
                    }

                    // go one step higher
                    priv = parent;
                    parent = parent->parent;

                } while (true);

                // split this node
                auto old_root = root;
                idx -= cur->rebalance_or_split(
                        const_cast<node**>(&root), root_lock, static_cast<int>(idx), parents);

                // release parent lock
                for (auto it = parents.rbegin(); it != parents.rend(); ++it) {
                    auto parent = *it;

                    // release this lock
                    if (parent) {
                        parent->lock.end_write();
                    } else {
                        if (old_root != root) {
                            root_lock.end_write();
                        } else {
                            root_lock.abort_write();
                        }
                    }
                }

                // insert element in right fragment
                if (((size_type)idx) > cur->numElements) {
                    // release current lock
                    cur->lock.end_write();

                    // insert in sibling
                    return insertKey(k, hints);
                }
            }

            // ok - no split necessary
            assert(cur->numElements < node::maxKeys && "Split required!");

            // move keys
            for (int j = static_cast<int>(cur->numElements); j > static_cast<int>(idx); --j) {
                cur->keys[j] = cur->keys[j - 1];
            }

            // insert new element
            cur->keys[idx] = k;
            cur->numElements++;

            // release lock on current node
            cur->lock.end_write();

            // remember last insertion position
            hints.last_insert.access(cur);
            return 1;
        }

#else
        // special handling for inserting first element
        if (empty()) {
            // create new node
            leftmost = new leaf_node();
            leftmost->numElements = 1;
            leftmost->keys[0] = k;
            root = leftmost;

            hints.last_insert.access(leftmost);

            return 1;
        }

        // insert using iterative implementation
        node* cur = root;

        auto checkHints = [&](node* last_insert) {
            if (!last_insert) return false;
            if (!weak_covers(last_insert, k)) return false;
            cur = last_insert;
            return true;
        };

        // test last insert
        if (hints.last_insert.any(checkHints)) {
            hint_stats.inserts.addHit();
        } else {
            hint_stats.inserts.addMiss();
        }

        while (true) {
            // handle inner nodes
            if (cur->inner) {
                auto a = &(cur->keys[0]);
                auto b = &(cur->keys[cur->numElements]);

                auto pos = search.lower_bound(k, a, b, weak_comp);
                auto idx = pos - a;

                // early exit for sets
                if (isSet && pos != b && weak_equal(*pos, k)) {
                    // update provenance information
                    if (typeid(Comparator) != typeid(WeakComparator)) {
                        return update(*pos, k) ? 2 : 0;
                    }

                    return 0;
                }

                cur = cur->getChild(idx);
                continue;
            }

            // the rest is for leaf nodes
            assert(!cur->inner);

            // -- insert node in leaf node --

            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);

            auto pos = search.upper_bound(k, a, b, weak_comp);
            auto idx = pos - a;

            // early exit for sets
            if (isSet && pos != a && weak_equal(*(pos - 1), k)) {
                // update provenance information
                if (typeid(Comparator) != typeid(WeakComparator)) {
                    return update(*(pos - 1), k) ? 2 : 0;
                }

                return 0;
            }

            if (cur->numElements >= node::maxKeys) {
                // split this node
                idx -= cur->rebalance_or_split(&root, root_lock, static_cast<int>(idx));

                // insert element in right fragment
                if (((size_type)idx) > cur->numElements) {
                    idx -= cur->numElements + 1;
                    cur = cur->parent->getChild(cur->position + 1);
                }
            }

            // ok - no split necessary
            assert(cur->numElements < node::maxKeys && "Split required!");

            // move keys
            for (int j = static_cast<int>(cur->numElements); j > idx; --j) {
                cur->keys[j] = cur->keys[j - 1];
            }

            // insert new element
            cur->keys[idx] = k;
            cur->numElements++;

            // remember last insertion position
            hints.last_insert.access(cur);

            return 1;
        }
#endif
    }

public:
    /**
     * Inserts the given range of elements into this tree.
     */
    template <typename Iter>
    void insert(const Iter& a, const Iter& b) {
        // TODO: improve this beyond a naive insert
        operation_hints hints;
        // a naive insert so far .. seems to work fine
        for (auto it = a; it != b; ++it) {
            // use insert with hint
            insert(*it, hints);
        }
    }

    // Obtains an iterator referencing the first element of the tree.
    iterator begin() const {
        return iterator(leftmost, 0);
    }

    // Obtains an iterator referencing the position after the last element of the tree.
    iterator end() const {
        return iterator();
    }

    /**
     * Partitions the full range of this set into up to a given number of chunks.
     * The chunks will cover approximately the same number of elements. Also, the
     * number of chunks will only approximate the desired number of chunks.
     *
     * @param num .. the number of chunks requested
     * @return a list of chunks partitioning this tree
     */
    std::vector<chunk> partition(size_type num) const {
        return getChunks(num);
    }

    std::vector<chunk> getChunks(size_type num) const {
        std::vector<chunk> res;
        if (empty()) {
            return res;
        }
        return root->collectChunks(res, num, begin(), end());
    }

    /**
     * Determines whether the given element is a member of this tree.
     */
    bool contains(const Key& k) const {
        operation_hints hints;
        return contains(k, hints);
    }

    /**
     * Determines whether the given element is a member of this tree.
     */
    bool contains(const Key& k, operation_hints& hints) const {
        return find(k, hints) != end();
    }

    /**
     * Answers membership from the leaf where the last find ended, if that leaf covers k
     * (a leaf covering k holds every tree key in its range). Returns 1 (present), 0 (absent)
     * or -1 (no hinted leaf covers k; the hints are not changed).
     */
    int findInHint(const Key& k, operation_hints& hints) const {
        int r = -1;
        hints.last_find_end.any([&](node* n) {
            if (!n || n->inner || !covers(n, k)) return false;
            auto a = &(n->keys[0]);
            auto b = &(n->keys[n->numElements]);
            auto pos = search(k, a, b, comp);
            r = (pos < b && equal(*pos, k)) ? 1 : 0;
            return true;
        });
        return r;
    }

    /**
     * Membership test with a finger search, for a tree that no thread modifies during the call
     * (e.g. the full relation while a fixpoint round evaluates its rules). Like contains(k, hints),
     * but when the node of the previous lookup does not cover k, the search climbs from that node
     * to the nearest ancestor whose key range covers k and descends from there instead of starting
     * at the root. Cheap when successive keys are close in index order. Every tree key strictly
     * inside the key range of a node lies in that node's subtree, so descending from a covering
     * ancestor finds k if it is present.
     *
     * Before that, k is compared with the two keys after the position where the previous lookup
     * ended in its node: head checks often probe keys in index order that the tree holds next to
     * each other (on spring 2objH, 55-80% of the hits of the busiest rules are the next key).
     * Equal to a key of a node of the tree means present, whichever node and position the hint
     * holds, so the probe needs no other validity condition than the bounds of the node.
     */
    bool containsFinger(const Key& k, operation_hints& hints, std::uint64_t* steps = nullptr) const {
        if (empty()) {
            return false;
        }
        node* cur = nullptr;
        hints.last_find_end.any([&](node* n) {
            cur = n;
            return true;
        });
        if (cur != nullptr) {
            const unsigned n = cur->numElements;
            const unsigned p = hints.finger_pos + 1;  // ~0u (no position) wraps to 0
            if (p < n && equal(cur->keys[p], k)) {
                hints.finger_pos = p;
                return true;
            }
            if (p + 1 < n && equal(cur->keys[p + 1], k)) {
                hints.finger_pos = p + 1;
                return true;
            }
        }
        // steps (optional statistics): [0] lookups, [1] levels climbed, [2] nodes searched,
        // [3] lookups that started at the root
        std::uint64_t climbed = 0;
        while (cur != nullptr && !covers(cur, k)) {
            cur = cur->parent;
            climbed++;
        }
        if (cur == nullptr) {
            cur = root;
        }
        if (steps != nullptr) {
            steps[0]++;
            steps[1] += climbed;
            steps[3] += (cur == root) ? 1 : 0;
        }
        while (true) {
            if (steps != nullptr) {
                steps[2]++;
            }
            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);
            auto pos = search(k, a, b, comp);
            if (pos < b && equal(*pos, k)) {
                hints.finger_pos = static_cast<unsigned>(pos - a);
                hints.last_find_end.access(cur);
                return true;
            }
            if (!cur->inner) {
                hints.finger_pos = static_cast<unsigned>(pos - a) - 1;
                hints.last_find_end.access(cur);
                return false;
            }
            cur = cur->getChild(pos - a);
        }
    }

    /**
     * Membership of the m <= 64 keys ks (out[i] = whether ks[i] is in the tree) for a tree that no
     * thread modifies during the call, with the descents interleaved: each pass searches one node of
     * every unfinished key and prefetches the child it descends to, so the cache misses of
     * different keys overlap instead of following one another (souffle::hck::HeadBatch). The
     * descents start at the lowest ancestor of the hinted node that covers every key (as in
     * containsFinger), else at the root; the hint is left at the node where the last key ended.
     *
     * Shared descents (compile-time SOUFFLE_BTREE_BATCH_SHARED, default 1; 0: one descent per key):
     * the keys of a batch mostly come in index order (head checks of a rule that scans an index),
     * and then most of them share their path down to a leaf with the key before. Runs of
     * non-decreasing keys descend together, and only the keys where the paths part are searched in
     * an inner node (on eclipse 1cs, 61% of the node searches of one descent per key were repeats
     * of a node that another key of the same batch had searched).
     */
#ifndef SOUFFLE_BTREE_BATCH_SHARED
#define SOUFFLE_BTREE_BATCH_SHARED 1
#endif
// containsBatch leaf searches: 1 = first check the position of the key before and the next one,
// 0 = binary search
#ifndef SOUFFLE_BTREE_BATCH_GALLOP
#define SOUFFLE_BTREE_BATCH_GALLOP 1
#endif
// see fingerStart
#ifndef SOUFFLE_BTREE_FINGER_MISS
#define SOUFFLE_BTREE_FINGER_MISS 1
#endif
    void containsBatch(const Key* ks, std::size_t m, bool* out, operation_hints& hints) const {
        assert(m <= 64 && "containsBatch takes at most 64 keys");
        if (empty()) {
            for (std::size_t i = 0; i < m; i++) {
                out[i] = false;
            }
            return;
        }
        node* start = nullptr;
        hints.last_find_end.any([&](node* n) {
            start = n;
            return true;
        });
        for (std::size_t i = 0; i < m && start != nullptr; i++) {
            while (start != nullptr && !covers(start, ks[i])) {
                start = start->parent;
            }
        }
        if (start == nullptr) {
            start = root;
        }
#if SOUFFLE_BTREE_BATCH_SHARED
        // the keys in runs of non-decreasing keys; a segment is a run part whose keys all lie in the
        // key range of its node's subtree. At an inner node, the first key of a segment is searched;
        // the keys after it that are less than the separator above its child go to that child with
        // it, without a search of their own (they lie between the same two separators); the next key
        // starts the next part. In a leaf, each key is searched from the position of the key before.
        struct Seg {
            node* n;
            unsigned char lo, hi;
        };
        Seg segA[64];
        Seg segB[64];
        Seg* segs = segA;
        Seg* nxt = segB;
        std::size_t ns = 0;
        {
            std::size_t lo = 0;
            for (std::size_t i = 1; i <= m; i++) {
                if (i == m || less(ks[i], ks[i - 1])) {
                    segs[ns++] = Seg{start, static_cast<unsigned char>(lo), static_cast<unsigned char>(i)};
                    lo = i;
                }
            }
        }
        node* last = nullptr;
        while (ns != 0) {
            std::size_t nn = 0;
            for (std::size_t q = 0; q < ns; q++) {
                node* c = segs[q].n;
                const std::size_t hi = segs[q].hi;
                auto a = &(c->keys[0]);
                auto b = &(c->keys[c->numElements]);
                auto from = a;
                if (!c->inner) {
#if SOUFFLE_BTREE_BATCH_GALLOP
                    // the next key of a run is mostly at the position of the key before or the one
                    // after it (spring 2objH: 15% and 46% of the leaf searches)
                    for (std::size_t i = segs[q].lo; i < hi; i++) {
                        const Key& k = ks[i];
                        auto pos = from;
                        int r = 1;
                        if (pos < b) {
                            r = comp(*pos, k);
                            if (r < 0 && ++pos < b) {
                                r = comp(*pos, k);
                                if (r < 0) {
                                    pos = search(k, pos + 1, b, comp);
                                    r = (pos < b && equal(*pos, k)) ? 0 : 1;
                                }
                            }
                        }
                        out[i] = (r == 0);
                        from = pos;
                    }
#else
                    for (std::size_t i = segs[q].lo; i < hi; i++) {
                        auto pos = search(ks[i], from, b, comp);
                        out[i] = pos < b && equal(*pos, ks[i]);
                        from = pos;
                    }
#endif
                    last = c;
                    continue;
                }
                std::size_t i = segs[q].lo;
                while (i < hi) {
                    auto pos = search(ks[i], from, b, comp);
                    from = pos;
                    if (pos < b && equal(*pos, ks[i])) {
                        out[i] = true;
                        last = c;
                        i++;
                        continue;
                    }
                    std::size_t j = i + 1;
                    if (pos == b) {
                        j = hi;
                    } else {
                        while (j < hi && less(ks[j], *pos)) {
                            j++;
                        }
                    }
                    node* ch = c->getChild(pos - a);
                    const char* pc = reinterpret_cast<const char*>(ch);
                    for (std::size_t off = 0; off < sizeof(leaf_node); off += 64) {
                        __builtin_prefetch(pc + off);
                    }
                    nxt[nn++] = Seg{ch, static_cast<unsigned char>(i), static_cast<unsigned char>(j)};
                    i = j;
                }
            }
            std::swap(segs, nxt);
            ns = nn;
        }
        if (last != nullptr) {
            hints.last_find_end.access(last);
            hints.finger_pos = ~0u;
        }
#else
        node* cur[64];
        unsigned char act[64];
        for (std::size_t i = 0; i < m; i++) {
            cur[i] = start;
            act[i] = static_cast<unsigned char>(i);
        }
        std::size_t na = m;
        node* last = nullptr;
        while (na != 0) {
            std::size_t w = 0;
            for (std::size_t j = 0; j < na; j++) {
                const std::size_t i = act[j];
                node* c = cur[i];
                auto a = &(c->keys[0]);
                auto b = &(c->keys[c->numElements]);
                auto pos = search(ks[i], a, b, comp);
                if (pos < b && equal(*pos, ks[i])) {
                    out[i] = true;
                    last = c;
                    continue;
                }
                if (!c->inner) {
                    out[i] = false;
                    last = c;
                    continue;
                }
                node* ch = c->getChild(pos - a);
                const char* p = reinterpret_cast<const char*>(ch);
                for (std::size_t off = 0; off < sizeof(leaf_node); off += 64) {
                    __builtin_prefetch(p + off);
                }
                cur[i] = ch;
                act[w++] = static_cast<unsigned char>(i);
            }
            na = w;
        }
        if (last != nullptr) {
            hints.last_find_end.access(last);
            hints.finger_pos = ~0u;
        }
#endif
    }

    /**
     * Locates the given key within this tree and returns an iterator
     * referencing its position. If not found, an end-iterator will be returned.
     */
    iterator find(const Key& k) const {
        operation_hints hints;
        return find(k, hints);
    }

    /**
     * Locates the given key within this tree and returns an iterator
     * referencing its position. If not found, an end-iterator will be returned.
     */
    iterator find(const Key& k, operation_hints& hints) const {
        if (empty()) {
            return end();
        }

        node* cur = root;

#if SOUFFLE_BTREE_FINGER_MISS
        // start at the node where the last find ended if it covers k, else at its lowest
        // covering ancestor (see fingerStart)
        hints.last_find_end.any([&](node* last_find_end) {
            if (!last_find_end) return false;
            cur = fingerStart(last_find_end, k);
            return true;
        });
#else
        auto checkHints = [&](node* last_find_end) {
            if (!last_find_end) return false;
            if (!covers(last_find_end, k)) return false;
            cur = last_find_end;
            return true;
        };

        // test last location searched (temporal locality)
        if (hints.last_find_end.any(checkHints)) {
            // register it as a hit
            hint_stats.contains.addHit();
        } else {
            // register it as a miss
            hint_stats.contains.addMiss();
        }
#endif

        // an iterative implementation (since 2/7 faster than recursive)

        while (true) {
            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);

            auto pos = search(k, a, b, comp);

            if (pos < b && equal(*pos, k)) {
                hints.last_find_end.access(cur);
                return iterator(cur, static_cast<field_index_type>(pos - a));
            }

            if (!cur->inner) {
                hints.last_find_end.access(cur);
                return end();
            }

            // continue search in child node
            cur = cur->getChild(pos - a);
        }
    }

    /**
     * Obtains a lower boundary for the given key -- hence an iterator referencing
     * the smallest value that is not less the given key. If there is no such element,
     * an end-iterator will be returned.
     */
    iterator lower_bound(const Key& k) const {
        operation_hints hints;
        return lower_bound(k, hints);
    }

    /**
     * Obtains a lower boundary for the given key -- hence an iterator referencing
     * the smallest value that is not less the given key. If there is no such element,
     * an end-iterator will be returned.
     */
    iterator lower_bound(const Key& k, operation_hints& hints) const {
        if (empty()) {
            return end();
        }

        node* cur = root;

#if SOUFFLE_BTREE_FINGER_MISS
        // start at the node where the last lower bound ended if it covers k, else at its lowest
        // covering ancestor (see fingerStart)
        hints.last_lower_bound_end.any([&](node* last_lower_bound_end) {
            if (!last_lower_bound_end) return false;
            cur = fingerStart(last_lower_bound_end, k);
            return true;
        });
#else
        auto checkHints = [&](node* last_lower_bound_end) {
            if (!last_lower_bound_end) return false;
            if (!covers(last_lower_bound_end, k)) return false;
            cur = last_lower_bound_end;
            return true;
        };

        // test last searched node
        if (hints.last_lower_bound_end.any(checkHints)) {
            hint_stats.lower_bound.addHit();
        } else {
            hint_stats.lower_bound.addMiss();
        }
#endif

        iterator res = end();
        while (true) {
            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);

            auto pos = search.lower_bound(k, a, b, comp);
            auto idx = static_cast<field_index_type>(pos - a);

            if (!cur->inner) {
                hints.last_lower_bound_end.access(cur);
                return (pos != b) ? iterator(cur, idx) : res;
            }

            if (isSet && pos != b && equal(*pos, k)) {
                return iterator(cur, idx);
            }

            if (pos != b) {
                res = iterator(cur, idx);
            }

            cur = cur->getChild(idx);
        }
    }

    /**
     * Obtains an upper boundary for the given key -- hence an iterator referencing
     * the first element that the given key is less than the referenced value. If
     * there is no such element, an end-iterator will be returned.
     */
    iterator upper_bound(const Key& k) const {
        operation_hints hints;
        return upper_bound(k, hints);
    }

    /**
     * Obtains an upper boundary for the given key -- hence an iterator referencing
     * the first element that the given key is less than the referenced value. If
     * there is no such element, an end-iterator will be returned.
     */
    /**
     * upper_bound(k) for a range whose lower bound lo is already known (lo <= k): searched in
     * the leaf of lo first, so a short range costs no second descent from the root.
     */
    iterator upper_bound_from(const iterator& lo, const Key& k, operation_hints& hints) const {
        const node* n = lo.cur;
        if (n != nullptr && !n->inner) {
            auto a = &(n->keys[lo.pos]);
            auto b = &(n->keys[n->numElements]);
            auto pos = search.upper_bound(k, a, b, comp);
            if (pos != b) {
                return iterator(n, static_cast<field_index_type>(pos - &(n->keys[0])));
            }
        }
        return upper_bound(k, hints);
    }

    iterator upper_bound(const Key& k, operation_hints& hints) const {
        if (empty()) {
            return end();
        }

        node* cur = root;

        auto checkHints = [&](node* last_upper_bound_end) {
            if (!last_upper_bound_end) return false;
            if (!coversUpperBound(last_upper_bound_end, k)) return false;
            cur = last_upper_bound_end;
            return true;
        };

        // test last search node
        if (hints.last_upper_bound_end.any(checkHints)) {
            hint_stats.upper_bound.addHit();
        } else {
            hint_stats.upper_bound.addMiss();
        }

        iterator res = end();
        while (true) {
            auto a = &(cur->keys[0]);
            auto b = &(cur->keys[cur->numElements]);

            auto pos = search.upper_bound(k, a, b, comp);
            auto idx = static_cast<field_index_type>(pos - a);

            if (!cur->inner) {
                hints.last_upper_bound_end.access(cur);
                return (pos != b) ? iterator(cur, idx) : res;
            }

            if (pos != b) {
                res = iterator(cur, idx);
            }

            cur = cur->getChild(idx);
        }
    }

    /**
     * Clears this tree.
     */
    void clear() {
        if (root != nullptr && reaper::inScope() && root->isInner() && root->getChild(0)->isInner() &&
                root->getChild(0)->getChild(0)->isInner()) {
            // inside a ClearGroup: a big tree's nodes are deleted by the reaper threads (Reaper.h)
            postToReaper(static_cast<inner_node*>(root));
            root = nullptr;
            leftmost = nullptr;
            count.store(0, std::memory_order_relaxed);
            return;
        }
        if (root != nullptr) {
            if (root->isLeaf()) {
                delete static_cast<leaf_node*>(root);
            } else {
                freeInner(static_cast<inner_node*>(root), 0);
            }
        }
        root = nullptr;
        leftmost = nullptr;
        count.store(0, std::memory_order_relaxed);
    }

    /**
     * Builds the tree from n distinct keys in ascending order; get(i) returns the i-th key.
     * The tree must be empty, and nobody else may access it during the call. The leaves are
     * filled by tasks (in parallel when called inside a parallel region); every leaf and
     * inner node is filled up to its capacity, except that the keys are spread evenly over
     * the nodes of each level.
     */
    template <typename Get>
    void bulkLoad(std::size_t n, const Get& get, unsigned fillPercent = 100) {
        static_assert(bulk_loadable, "bulkLoad needs a set ordered by key identity");
        assert(empty());
        if (n == 0) {
            return;
        }
        // keys per node: the capacity, or the given share of it (room for later inserts)
        const std::size_t C = std::max<std::size_t>(
                2, std::min<std::size_t>(node::maxKeys, node::maxKeys * std::min(fillPercent, 100u) / 100));
        // leaf i holds inLeaves/nLeaves (+1 for the first rem leaves) keys; one separator key
        // follows every leaf but the last and goes to the level above
        const std::size_t nLeaves = (n + C + 1) / (C + 1);
        const std::size_t inLeaves = n - (nLeaves - 1);
        const std::size_t lbase = inLeaves / nLeaves;
        const std::size_t lrem = inLeaves % nLeaves;
        auto leafStart = [&](std::size_t i) { return i * lbase + std::min(i, lrem) + i; };
        std::vector<node*> level(nLeaves);
        std::vector<Key> seps(nLeaves - 1);
        const std::size_t spareL = spareLeaves.size();
        auto fillLeaf = [&](std::size_t i) {
            auto* l = i < spareL ? new (spareLeaves[i]) leaf_node() : new leaf_node();
            const std::size_t s = leafStart(i);
            const std::size_t e = s + lbase + (i < lrem ? 1 : 0);
            for (std::size_t g = s; g < e; ++g) {
                l->keys[g - s] = get(g);
            }
            l->numElements = e - s;
            level[i] = l;
            if (i + 1 < nLeaves) {
                seps[i] = get(e);
            }
        };
#ifdef _OPENMP
        if (nLeaves >= 64) {
            const std::size_t grain = 64;
            const std::size_t nb = (nLeaves + grain - 1) / grain;
#pragma omp taskloop default(shared) num_tasks(boundedTasks(nb))
            for (std::size_t b = 0; b < nb; ++b) {
                const std::size_t hi = std::min(nLeaves, (b + 1) * grain);
                for (std::size_t i = b * grain; i < hi; ++i) {
                    fillLeaf(i);
                }
            }
        } else
#endif
        {
            for (std::size_t i = 0; i < nLeaves; ++i) {
                fillLeaf(i);
            }
        }
        leaf_node* first = static_cast<leaf_node*>(level[0]);
        const std::size_t spareI = spareInners.size();
        std::size_t innerUsed = 0;
        // inner levels: m children and m-1 separators become N nodes and N-1 separators
        while (level.size() > 1) {
            const std::size_t m = level.size();
            const std::size_t N = (m + C) / (C + 1);
            const std::size_t base = m / N;
            const std::size_t rem = m % N;
            std::vector<node*> up(N);
            std::vector<Key> upSeps(N - 1);
            // node j takes the c children from idx on; the first level writes the parent of every
            // leaf, so big levels are built by tasks too
            auto fillInner = [&](std::size_t j) {
                const std::size_t c = base + (j < rem ? 1 : 0);
                const std::size_t idx = j * base + std::min(j, rem);
                const std::size_t si = innerUsed + j;
                auto* in = si < spareI ? new (spareInners[si]) inner_node() : new inner_node();
                for (std::size_t t = 0; t < c; ++t) {
                    node* child = level[idx + t];
                    in->children[t] = child;
                    child->parent = in;
                    child->position = static_cast<field_index_type>(t);
                    if (t + 1 < c) {
                        in->keys[t] = seps[idx + t];
                    }
                }
                in->numElements = c - 1;
                if (j + 1 < N) {
                    upSeps[j] = seps[idx + c - 1];
                }
                up[j] = in;
            };
#ifdef _OPENMP
            if (N >= 256) {
                const std::size_t grain = 16;
                const std::size_t nb = (N + grain - 1) / grain;
#pragma omp taskloop default(shared) num_tasks(boundedTasks(nb))
                for (std::size_t b = 0; b < nb; ++b) {
                    const std::size_t hi = std::min(N, (b + 1) * grain);
                    for (std::size_t j = b * grain; j < hi; ++j) {
                        fillInner(j);
                    }
                }
            } else
#endif
            {
                for (std::size_t j = 0; j < N; ++j) {
                    fillInner(j);
                }
            }
            level.swap(up);
            seps.swap(upSeps);
            innerUsed += N;
        }
        // drop the spare nodes now in the tree; the rest stay spare
        spareLeaves.erase(spareLeaves.begin(), spareLeaves.begin() + static_cast<std::ptrdiff_t>(std::min(spareL, nLeaves)));
        spareInners.erase(spareInners.begin(), spareInners.begin() + static_cast<std::ptrdiff_t>(std::min(spareI, innerUsed)));
        level[0]->parent = nullptr;
        level[0]->position = 0;
        leftmost = first;
        root = level[0];
        // the n keys are distinct (precondition): the built tree holds exactly n elements
        count.store(n, std::memory_order_relaxed);
    }

    /**
     * Clears this tree. A big tree (four levels or more) cleared outside of a parallel region
     * is freed by the tasks of a parallel region of its own (env SOUFFLE_PAR_CLEAR=0: off).
     */
    void clearParallel() {
        if (reaper::inScope()) {
            clear();  // posts a big tree to the reaper
            return;
        }
        if (root != nullptr && reaper::anyPurge() && root->isInner() && root->getChild(0)->isInner() &&
                root->getChild(0)->getChild(0)->isInner()) {
            // a purge outside a ClearGroup (e.g. of a relation no later statement reads)
            postToReaper(static_cast<inner_node*>(root));
            root = nullptr;
            leftmost = nullptr;
            count.store(0, std::memory_order_relaxed);
            return;
        }
#ifdef _OPENMP
        if (root != nullptr && !omp_in_parallel() && root->isInner() && root->getChild(0)->isInner() &&
                root->getChild(0)->getChild(0)->isInner() && parallelClearOn() && omp_get_max_threads() > 1) {
            auto* r = static_cast<inner_node*>(root);
            root = nullptr;
            leftmost = nullptr;
            count.store(0, std::memory_order_relaxed);
#pragma omp parallel num_threads(roundTeam())
#pragma omp single
            freeInner(r, 0);
            return;
        }
#endif
        clear();
    }

    /**
     * Clears this tree and keeps its nodes for the next bulkLoad() of this tree, which builds its
     * nodes in them instead of allocating new ones (a relation emptied and refilled every round).
     * Spare nodes of an earlier call that no bulk load took are freed first, so at most the nodes of
     * the last cleared tree are kept. Env SOUFFLE_NODE_REUSE=0: clearParallel() instead.
     */
    void clearKeepNodes() {
        if (!nodeReuseOn()) {
            clearParallel();
            return;
        }
        freeSpares();
        if (root != nullptr) {
            // the tree is balanced: the children of nodes one level above the leaves are leaves,
            // collected without reading them
            std::size_t height = 0;
            for (node* n = root; n->isInner(); n = static_cast<inner_node*>(n)->children[0]) {
                height++;
            }
            if (height == 0) {
                spareLeaves.push_back(static_cast<leaf_node*>(root));
            } else {
                collectNodes(static_cast<inner_node*>(root), height);
            }
        }
        root = nullptr;
        leftmost = nullptr;
        count.store(0, std::memory_order_relaxed);
        // spare cap: keep at most about the size of the recent rounds (2x the biggest of the last
        // three clears, at least SOUFFLE_SPARE_CAP_MB of leaves); the nodes of a one-off big round
        // (a burst) are freed now instead of being held for rounds that never use them.
        // SOUFFLE_SPARE_CAP=0: keep all (old)
        const std::size_t nl = spareLeaves.size();
        if (spareCapOn() && recentClears > 0) {
            std::size_t m = 0;
            for (unsigned i = 0; i < std::min(recentClears, 3u); i++) {
                m = std::max(m, recentLeaves[i]);
            }
            const std::size_t capL = std::max(2 * m, spareCapMinLeaves());
            if (nl > capL) {
                const std::size_t ni = spareInners.size();
                const std::size_t capI = std::min(ni, static_cast<std::size_t>(
                        static_cast<double>(ni) * static_cast<double>(capL) / static_cast<double>(nl)) + 1);
                freeSpares(capL, capI);
            }
        }
        recentLeaves[recentClears % 3] = nl;
        recentClears++;
    }

    static bool spareCapOn() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_SPARE_CAP");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    static std::size_t spareCapMinLeaves() {
        static const std::size_t v = [] {
            const char* e = std::getenv("SOUFFLE_SPARE_CAP_MB");
            const std::size_t mb = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(64);
            return std::max<std::size_t>(1, (mb << 20) / sizeof(leaf_node));
        }();
        return v;
    }

    /** Bytes of the spare nodes kept by clearKeepNodes() (diagnosis, MemDump.h) */
    size_type spareBytes() const {
        return spareLeaves.size() * sizeof(leaf_node) + spareInners.size() * sizeof(inner_node);
    }

    static bool nodeReuseOn() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_NODE_REUSE");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    static bool parallelClearOn() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_PAR_CLEAR");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

private:
    /** Adds inner node n (h levels above the leaves) and its subtree to the spare nodes. */
    void collectNodes(inner_node* n, std::size_t h) {
        const unsigned k = n->numElements + 1;
        if (h == 1) {
            for (unsigned i = 0; i < k; ++i) {
                spareLeaves.push_back(static_cast<leaf_node*>(n->children[i]));
            }
        } else {
            for (unsigned i = 0; i < k; ++i) {
                collectNodes(static_cast<inner_node*>(n->children[i]), h - 1);
            }
        }
        spareInners.push_back(n);
    }

    /** Spare nodes from which freeSpares() deletes them by tasks inside a parallel region (env SOUFFLE_SPARE_FREE_PAR, 0 = never). */
    static std::size_t spareFreeParMin() {
        static const std::size_t v = [] {
            const char* e = std::getenv("SOUFFLE_SPARE_FREE_PAR");
            return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(32768);
        }();
        return v;
    }

    /**
     * Frees the spare nodes (their content is stale: an inner node's children are not its own).
     * Many spare nodes (those of a big delta that the next, smaller rounds did not reuse) are
     * deleted by the tasks of a task loop when this runs inside a parallel region (a task of a
     * souffle::bulk::ClearGroup): one thread deleting tens of millions of nodes held up the team
     * for more than a second.
     */
    void freeSpares(std::size_t keepL = 0, std::size_t keepI = 0) {
        const std::size_t l0 = std::min(keepL, spareLeaves.size());
        const std::size_t i0 = std::min(keepI, spareInners.size());
#ifdef _OPENMP
        const std::size_t nl = spareLeaves.size() - l0;
        const std::size_t ni = spareInners.size() - i0;
        const std::size_t parMin = spareFreeParMin();
        if (parMin != 0 && nl + ni >= parMin && omp_in_parallel() && omp_get_num_threads() > 1) {
            constexpr std::size_t G = 4096;
            const std::size_t nbl = (nl + G - 1) / G;
            const std::size_t nbi = (ni + G - 1) / G;
#pragma omp taskloop default(shared) num_tasks(boundedTasks(nbl + nbi))
            for (std::size_t b = 0; b < nbl + nbi; ++b) {
                if (b < nbl) {
                    const std::size_t hi = l0 + std::min(nl, (b + 1) * G);
                    for (std::size_t i = l0 + b * G; i < hi; ++i) {
                        delete spareLeaves[i];
                    }
                } else {
                    const std::size_t lo = i0 + (b - nbl) * G;
                    const std::size_t hi = std::min(i0 + ni, lo + G);
                    for (std::size_t i = lo; i < hi; ++i) {
                        inner_node* in = spareInners[i];
                        in->numElements = 0;
                        in->children[0] = nullptr;
                        delete in;
                    }
                }
            }
            trimSpareVectors(l0, i0);
            return;
        }
#endif
        for (std::size_t i = l0; i < spareLeaves.size(); ++i) {
            delete spareLeaves[i];
        }
        for (std::size_t i = i0; i < spareInners.size(); ++i) {
            inner_node* in = spareInners[i];
            in->numElements = 0;
            in->children[0] = nullptr;
            delete in;
        }
        trimSpareVectors(l0, i0);
    }

    /** Keep the first l0 spare leaves and i0 spare inner nodes (the rest were deleted). */
    void trimSpareVectors(std::size_t l0, std::size_t i0) {
        if (l0 == 0) {
            std::vector<leaf_node*>().swap(spareLeaves);
        } else {
            spareLeaves.resize(l0);
            spareLeaves.shrink_to_fit();
        }
        if (i0 == 0) {
            std::vector<inner_node*>().swap(spareInners);
        } else {
            spareInners.resize(i0);
            spareInners.shrink_to_fit();
        }
    }

    /**
     * Deletes an inner node and its subtree. Called inside a parallel region (a task of a
     * souffle::bulk::ClearGroup), the subtrees of the top three levels are freed by tasks (two
     * levels gave a few hundred tasks for a tree of a billion tuples: the last ones kept the team
     * waiting).
     */
    /** Detach the subtrees two levels below n and post their deletes to the reaper; n and its children go too. */
    static void postToReaper(inner_node* n) {
        std::vector<std::function<void()>> items;
        const unsigned k = n->numElements + 1;
        for (unsigned i = 0; i < k; ++i) {
            auto* c = static_cast<inner_node*>(n->children[i]);
            n->children[i] = nullptr;
            const unsigned kc = c->numElements + 1;
            for (unsigned j = 0; j < kc; ++j) {
                node* g = c->children[j];
                c->children[j] = nullptr;
                items.emplace_back([g] {
                    if (g->isLeaf()) {
                        delete static_cast<leaf_node*>(g);
                    } else {
                        delete static_cast<inner_node*>(g);
                    }
                });
            }
            items.emplace_back([c] { delete c; });
        }
        items.emplace_back([n] { delete n; });
        reaper::Reaper::get().post(std::move(items));
    }

    static void freeInner(inner_node* n, int depth) {
#ifdef _OPENMP
        if (depth < 3 && omp_in_parallel() && n->getChild(0)->isInner()) {
            const unsigned k = n->numElements + 1;
            for (unsigned i = 0; i < k; ++i) {
                auto* c = static_cast<inner_node*>(n->children[i]);
                n->children[i] = nullptr;
#pragma omp task default(none) firstprivate(c, depth)
                freeInner(c, depth + 1);
            }
#pragma omp taskwait
        }
#endif
        (void)depth;
        delete n;
    }

public:

    /**
     * Swaps the content of this tree with the given tree. This
     * is a much more efficient operation than creating a copy and
     * realizing the swap utilizing assignment operations.
     */
    void swap(btree& other) {
        // swap the content
        std::swap(root, other.root);
        std::swap(leftmost, other.leftmost);
        const size_type mine = count.load(std::memory_order_relaxed);
        count.store(other.count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        other.count.store(mine, std::memory_order_relaxed);
    }

    // Implementation of the assignment operation for trees.
    btree& operator=(const btree& other) {
        // check identity
        if (this == &other) {
            return *this;
        }

        // create a deep-copy of the content of the other tree
        // shortcut for empty sets
        if (other.empty()) {
            return *this;
        }

        // clone content (deep copy)
        root = other.root->clone();

        // update leftmost reference
        auto tmp = root;
        while (!tmp->isLeaf()) {
            tmp = tmp->getChild(0);
        }
        leftmost = static_cast<leaf_node*>(tmp);
        count.store(other.count.load(std::memory_order_relaxed), std::memory_order_relaxed);

        // done
        return *this;
    }

    // Implementation of an equality operation for trees.
    bool operator==(const btree& other) const {
        // check identity
        if (this == &other) {
            return true;
        }

        // check size
        if (size() != other.size()) {
            return false;
        }
        if (size() < other.size()) {
            return other == *this;
        }

        // check content
        for (const auto& key : other) {
            if (!contains(key)) {
                return false;
            }
        }
        return true;
    }

    // Implementation of an inequality operation for trees.
    bool operator!=(const btree& other) const {
        return !(*this == other);
    }

    // -- for debugging --

    // Determines the number of levels contained in this tree.
    size_type getDepth() const {
        return (empty()) ? 0 : root->getDepth();
    }

    // Determines the number of nodes contained in this tree.
    size_type getNumNodes() const {
        return (empty()) ? 0 : root->countNodes();
    }

    // Determines the amount of memory used by this data structure
    size_type getMemoryUsage() const {
        return sizeof(*this) + (empty() ? 0 : root->getMemoryUsage());
    }

    /*
     * Prints a textual representation of this tree to the given
     * output stream (mostly for debugging and tuning).
     */
    void printTree(std::ostream& out = std::cout) const {
        out << "B-Tree with " << size() << " elements:\n";
        if (empty()) {
            out << " - empty - \n";
        } else {
            root->printTree(out, "");
        }
    }

    /**
     * Prints a textual summary of statistical properties of this
     * tree to the given output stream (for debugging and tuning).
     */
    void printStats(std::ostream& out = std::cout) const {
        auto nodes = getNumNodes();
        out << " ---------------------------------\n";
        out << "  Elements: " << size() << "\n";
        out << "  Depth:    " << (empty() ? 0 : root->getDepth()) << "\n";
        out << "  Nodes:    " << nodes << "\n";
        out << " ---------------------------------\n";
        out << "  Size of inner node: " << sizeof(inner_node) << "\n";
        out << "  Size of leaf node:  " << sizeof(leaf_node) << "\n";
        out << "  Size of Key:        " << sizeof(Key) << "\n";
        out << "  max keys / node:    " << node::maxKeys << "\n";
        out << "  avg keys / node:    " << (nodes == 0 ? 0 : ((double)size() / (double)nodes)) << "\n";
        out << "  avg filling rate:   "
            << (nodes == 0 ? 0 : (((double)size() / (double)nodes) / node::maxKeys)) << "\n";
        out << "  Memory usage:       " << (getMemoryUsage() / 1'000'000) << "MB\n";
        out << " ---------------------------------\n";
        out << "  insert-hint (hits/misses/total): " << hint_stats.inserts.getHits() << "/"
            << hint_stats.inserts.getMisses() << "/" << hint_stats.inserts.getAccesses() << "\n";
        out << "  contains-hint(hits/misses/total):" << hint_stats.contains.getHits() << "/"
            << hint_stats.contains.getMisses() << "/" << hint_stats.contains.getAccesses() << "\n";
        out << "  lower-bound-hint (hits/misses/total):" << hint_stats.lower_bound.getHits() << "/"
            << hint_stats.lower_bound.getMisses() << "/" << hint_stats.lower_bound.getAccesses() << "\n";
        out << "  upper-bound-hint (hits/misses/total):" << hint_stats.upper_bound.getHits() << "/"
            << hint_stats.upper_bound.getMisses() << "/" << hint_stats.upper_bound.getAccesses() << "\n";
        out << " ---------------------------------\n";
    }

    /**
     * Checks the consistency of this tree.
     */
    bool check() {
        auto ok = empty() || root->check(comp, root);
        if (!ok) {
            printTree();
        }
        return ok;
    }

    /**
     * A static member enabling the bulk-load of ordered data into an empty
     * tree. This function is much more efficient in creating a index over
     * an ordered set of elements than an iterative insertion of values.
     *
     * @tparam Iter .. the type of iterator specifying the range
     *                     it must be a random-access iterator
     */
    template <typename R, typename Iter>
    static typename std::enable_if<std::is_same<typename std::iterator_traits<Iter>::iterator_category,
                                           std::random_access_iterator_tag>::value,
            R>::type
    load(const Iter& a, const Iter& b) {
        // quick exit - empty range
        if (a == b) {
            return R();
        }

        // resolve tree recursively
        auto root = buildSubTree(a, b - 1);

        // find leftmost node
        node* leftmost = root;
        while (!leftmost->isLeaf()) {
            leftmost = leftmost->getChild(0);
        }

        // build result
        return R(b - a, root, static_cast<leaf_node*>(leftmost));
    }

protected:
    /**
     * Where find(k) and lower_bound(k) start (compile-time SOUFFLE_BTREE_FINGER_MISS, default 1;
     * 0: at the hinted node if it covers k, else at the root): the lowest node on the path from the
     * hinted node n up to the root whose key range covers k, else the root. Every tree key strictly
     * inside the key range of a node lies in that node's subtree, and a key equal to an end of the
     * range is the node's own key, so a search from a covering node finds what a search from the
     * root finds; when the hinted leaf misses, the next key is mostly in a nearby subtree (on spring
     * 2objH, a covering ancestor below the root exists for 62% of the find misses and 74% of the
     * lower-bound misses, 1.4 and 2.3 levels up: 28% and 23% fewer node searches).
     * For a tree that no thread modifies during the call, as for any hint use.
     */
    node* fingerStart(node* n, const Key& k) const {
        while (n->parent != nullptr && !covers(n, k)) {
            n = n->parent;
        }
        return n;
    }

    /**
     * Determines whether the range covered by the given node is also
     * covering the given key value.
     */
    bool covers(const node* node, const Key& k) const {
        if (isSet) {
            // in sets we can include the ends as covered elements
            return !node->isEmpty() && !less(k, node->keys[0]) && !less(node->keys[node->numElements - 1], k);
        }
        // in multi-sets the ends may not be completely covered
        return !node->isEmpty() && less(node->keys[0], k) && less(k, node->keys[node->numElements - 1]);
    }

    /**
     * Determines whether the range covered by the given node is also
     * covering the given key value.
     */
    bool weak_covers(const node* node, const Key& k) const {
        if (isSet) {
            // in sets we can include the ends as covered elements
            return !node->isEmpty() && !weak_less(k, node->keys[0]) &&
                   !weak_less(node->keys[node->numElements - 1], k);
        }
        // in multi-sets the ends may not be completely covered
        return !node->isEmpty() && weak_less(node->keys[0], k) &&
               weak_less(k, node->keys[node->numElements - 1]);
    }

private:
    /**
     * Determines whether the range covered by this node covers
     * the upper bound of the given key.
     */
    bool coversUpperBound(const node* node, const Key& k) const {
        // ignore edges
        return !node->isEmpty() && !less(k, node->keys[0]) && less(k, node->keys[node->numElements - 1]);
    }

    // Utility function for the load operation above.
    template <typename Iter>
    static node* buildSubTree(const Iter& a, const Iter& b) {
        const int N = node::maxKeys;

        // divide range in N+1 sub-ranges
        int64_t length = (b - a) + 1;

        // terminal case: length is less then maxKeys
        if (length <= N) {
            // create a leaf node
            node* res = new leaf_node();
            res->numElements = length;

            for (int i = 0; i < length; ++i) {
                res->keys[i] = a[i];
            }

            return res;
        }

        // recursive case - compute step size
        int numKeys = N;
        int64_t step = ((length - numKeys) / (numKeys + 1));

        while (numKeys > 1 && (step < N / 2)) {
            numKeys--;
            step = ((length - numKeys) / (numKeys + 1));
        }

        // create inner node
        node* res = new inner_node();
        res->numElements = numKeys;

        Iter c = a;
        for (int i = 0; i < numKeys; i++) {
            // get dividing key
            res->keys[i] = c[step];

            // get sub-tree
            auto child = buildSubTree(c, c + (step - 1));
            child->parent = res;
            child->position = i;
            res->getChildren()[i] = child;

            c = c + (step + 1);
        }

        // and the remaining part
        auto child = buildSubTree(c, b);
        child->parent = res;
        child->position = numKeys;
        res->getChildren()[numKeys] = child;

        // done
        return res;
    }
};  // namespace souffle

// Instantiation of static member search.
template <typename Key, typename Comparator, typename Allocator, unsigned blockSize, typename SearchStrategy,
        bool isSet, typename WeakComparator, typename Updater>
const SearchStrategy
        btree<Key, Comparator, Allocator, blockSize, SearchStrategy, isSet, WeakComparator, Updater>::search;

}  // end namespace detail

/**
 * A b-tree based set implementation.
 *
 * @tparam Key             .. the element type to be stored in this set
 * @tparam Comparator     .. a class defining an order on the stored elements
 * @tparam Allocator     .. utilized for allocating memory for required nodes
 * @tparam blockSize    .. determines the number of bytes/block utilized by leaf nodes
 * @tparam SearchStrategy .. enables switching between linear, binary or any other search strategy
 */
template <typename Key, typename Comparator = detail::comparator<Key>,
        typename Allocator = std::allocator<Key>,  // is ignored so far
        unsigned blockSize = 256,
        typename SearchStrategy = typename souffle::detail::default_strategy<Key>::type,
        typename WeakComparator = Comparator, typename Updater = souffle::detail::updater<Key>>
class btree_set : public souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy, true,
                          WeakComparator, Updater> {
    using super = souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy, true,
            WeakComparator, Updater>;

    friend class souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy, true,
            WeakComparator, Updater>;

public:
    /**
     * A default constructor creating an empty set.
     */
    btree_set(const Comparator& comp = Comparator(), const WeakComparator& weak_comp = WeakComparator())
            : super(comp, weak_comp) {}

    /**
     * A constructor creating a set based on the given range.
     */
    template <typename Iter>
    btree_set(const Iter& a, const Iter& b) {
        this->insert(a, b);
    }

    // A copy constructor.
    btree_set(const btree_set& other) : super(other) {}

    // A move constructor.
    btree_set(btree_set&& other) : super(std::move(other)) {}

private:
    // A constructor required by the bulk-load facility.
    template <typename s, typename n, typename l>
    btree_set(s size, n* root, l* leftmost) : super(size, root, leftmost) {}

public:
    // Support for the assignment operator.
    btree_set& operator=(const btree_set& other) {
        super::operator=(other);
        return *this;
    }

    // Support for the bulk-load operator.
    template <typename Iter>
    static btree_set load(const Iter& a, const Iter& b) {
        return super::template load<btree_set>(a, b);
    }
};

/**
 * A b-tree based multi-set implementation.
 *
 * @tparam Key             .. the element type to be stored in this set
 * @tparam Comparator     .. a class defining an order on the stored elements
 * @tparam Allocator     .. utilized for allocating memory for required nodes
 * @tparam blockSize    .. determines the number of bytes/block utilized by leaf nodes
 * @tparam SearchStrategy .. enables switching between linear, binary or any other search strategy
 */
template <typename Key, typename Comparator = detail::comparator<Key>,
        typename Allocator = std::allocator<Key>,  // is ignored so far
        unsigned blockSize = 256,
        typename SearchStrategy = typename souffle::detail::default_strategy<Key>::type,
        typename WeakComparator = Comparator, typename Updater = souffle::detail::updater<Key>>
class btree_multiset : public souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy,
                               false, WeakComparator, Updater> {
    using super = souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy, false,
            WeakComparator, Updater>;

    friend class souffle::detail::btree<Key, Comparator, Allocator, blockSize, SearchStrategy, false,
            WeakComparator, Updater>;

public:
    /**
     * A default constructor creating an empty set.
     */
    btree_multiset(const Comparator& comp = Comparator(), const WeakComparator& weak_comp = WeakComparator())
            : super(comp, weak_comp) {}

    /**
     * A constructor creating a set based on the given range.
     */
    template <typename Iter>
    btree_multiset(const Iter& a, const Iter& b) {
        this->insert(a, b);
    }

    // A copy constructor.
    btree_multiset(const btree_multiset& other) : super(other) {}

    // A move constructor.
    btree_multiset(btree_multiset&& other) : super(std::move(other)) {}

private:
    // A constructor required by the bulk-load facility.
    template <typename s, typename n, typename l>
    btree_multiset(s size, n* root, l* leftmost) : super(size, root, leftmost) {}

public:
    // Support for the assignment operator.
    btree_multiset& operator=(const btree_multiset& other) {
        super::operator=(other);
        return *this;
    }

    // Support for the bulk-load operator.
    template <typename Iter>
    static btree_multiset load(const Iter& a, const Iter& b) {
        return super::template load<btree_multiset>(a, b);
    }
};

}  // end of namespace souffle
