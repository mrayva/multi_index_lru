// Copyright 2024 Yandex LLC and userver contributors
// Copyright 2026 multi_index_lru contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

/// @file multi_index_lru/container.hpp
/// @brief LRU container based on boost::multi_index

#include <boost/multi_index/identity.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index_container.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace multi_index_lru {

template <typename Value, typename IndexSpecifierList, typename Allocator, typename Clock>
class ExpirableContainer;

namespace detail {

/// Check if type is boost::mpl::na (placeholder type)
template <typename T>
concept is_mpl_na = requires(T& t) { t.~na(); };

/// Helper to prepend sequenced index to existing indices
template <typename... Indices>
struct lazy_add_seq {
    using type = boost::multi_index::indexed_by<boost::multi_index::sequenced<>, Indices...>;
};

/// Helper to prepend sequenced index but skip last na index
template <typename... Indices>
struct lazy_add_seq_no_last {
private:
    template <std::size_t... I>
    static auto makeWithoutLast(std::index_sequence<I...>) {
        using Tuple = std::tuple<Indices...>;
        return boost::multi_index::indexed_by<
            boost::multi_index::sequenced<>,
            std::tuple_element_t<I, Tuple>...>{};
    }

public:
    using type = decltype(makeWithoutLast(std::make_index_sequence<sizeof...(Indices) - 1>{}));
};

/// Prepend a sequenced index to an indexed_by list for LRU tracking
template <typename IndexList>
struct add_seq_index {};

template <typename... Indices>
struct add_seq_index<boost::multi_index::indexed_by<Indices...>> {
    using LastType = decltype((Indices{}, ...));

    using type = typename std::conditional_t<
        is_mpl_na<LastType>,
        lazy_add_seq_no_last<Indices...>,
        lazy_add_seq<Indices...>>::type;
};

template <typename IndexList>
using add_seq_index_t = typename add_seq_index<IndexList>::type;

/// Counts the real (non-na) index specifiers in an indexed_by<...> list.
///
/// Deliberately does NOT use boost::mpl::size<BoostContainer::index_type_list>:
/// that type is an mpl::vector on Boost < 1.91 but an mp11::mp_list from the
/// 1.91 MPL->Mp11 refactor onward (see README's "Using Recent
/// Boost.MultiIndex" section), and neither of mpl::size/mp11::mp_size
/// understands the other's sequence -- confirmed by actually compiling both
/// against system Boost 1.88 and a fetched Boost 1.92 side by side, each
/// failing on the other's index_type_list. Probing with get<N>() for
/// increasing N doesn't work either: an out-of-range N hits a
/// BOOST_STATIC_ASSERT inside multi_index_container itself (also confirmed
/// by compiling it), which is a hard error, not something `requires` can
/// treat as "not satisfied" -- static_assert is not SFINAE.
///
/// So instead this counts Indices... directly, the same way
/// add_seq_index<indexed_by<Indices...>> above already has to: indexed_by's
/// template has a large fixed arity with every unfilled slot defaulted to
/// boost::mpl::na, and that padding is part of the type -- indexed_by<A,B>
/// and indexed_by<A,B,na,na,...> are the same type -- so a partial
/// specialization matching indexed_by<Indices...> always binds Indices...
/// to the full padded slot count (verified empirically: 20 for this
/// installation's BOOST_MULTI_INDEX_LIMIT_INDEXED_BY_SIZE). Filtering that
/// pack with is_mpl_na (already used by add_seq_index for the same padding)
/// gives the true count portably, without depending on how any particular
/// Boost version represents the index list internally.
template <typename IndexList>
struct real_index_count;

template <typename... Indices>
struct real_index_count<boost::multi_index::indexed_by<Indices...>> {
    static constexpr std::size_t value = (0 + ... + (is_mpl_na<Indices> ? 0 : 1));
};

template <typename IndexList>
inline constexpr std::size_t real_index_count_v = real_index_count<IndexList>::value;

/// Calls reserve(n) on every index of `container` that supports it.
/// hashed_index's bucket array and random_access_index's underlying
/// vector both expose reserve(size_type) -- detected per-index via
/// `requires` rather than assuming which index kinds are present, so
/// this works unmodified for any IndexSpecifierList. ordered_index,
/// ranked_index, and the sequenced (LRU) index at position 0 have no
/// reserve() and are silently skipped by the same check.
///
/// Boost's hashed_index has no cached per-node hash (verified against
/// the installed headers: hash_index_node.hpp stores only prior()/
/// next() pointers), so its bucket array is sized from a fixed table
/// of prime counts and grown incrementally -- every growth step
/// rehashes (recomputes Hash() for) every element already inserted.
/// Container already knows the final size (max_size) before the first
/// insert, so reserving up front avoids that incremental rehashing
/// entirely instead of paying for it as the cache fills from empty.
///
/// The up-front reservation is capped at max_eager_reserve elements: a very
/// large max_size is a common way to say "effectively unlimited", and
/// reserving for it literally would commit gigabytes (or throw) for a cache
/// that may never hold more than a handful of entries. Past the cap the
/// indices simply go back to growing incrementally.
inline constexpr std::size_t max_eager_reserve = std::size_t{1} << 22;

template <typename BoostContainer, std::size_t... I>
void reserve_supported_indices(BoostContainer& container, std::size_t n, std::index_sequence<I...>) {
    n = std::min(n, max_eager_reserve);
    (
        [&] {
            auto& index = container.template get<I>();
            if constexpr (requires { index.reserve(n); }) {
                index.reserve(n);
            }
        }(),
        ...);
}

/// Wrapper that adds timestamp to stored values for TTL tracking
template <typename Value, typename Clock = std::chrono::steady_clock>
struct TimestampedValue {
    Value value;
    mutable typename Clock::time_point last_accessed;
    
    TimestampedValue() = default;

    explicit TimestampedValue(const Value& val)
        : TimestampedValue(Clock::now(), val) {}

    explicit TimestampedValue(Value&& val)
        : TimestampedValue(Clock::now(), std::move(val)) {}

    TimestampedValue(typename Clock::time_point now, const Value& val)
        : value(val), last_accessed(now) {}
        
    TimestampedValue(typename Clock::time_point now, Value&& val)
        : value(std::move(val)), last_accessed(now) {}
    
    // Implicit conversions for transparent access
    operator Value&() { return value; }
    operator const Value&() const { return value; }
    
    Value* operator->() { return &value; }
    const Value* operator->() const { return &value; }

    Value& operator*() { return value; }
    const Value& operator*() const { return value; }
    
    Value& get() { return value; }
    const Value& get() const { return value; }
};

/// Iterator wrapper that transparently unwraps TimestampedValue
template <typename Iterator>
class TimestampedIteratorWrapper {
public:
    using iterator_type = Iterator;
    using wrapped_type = typename std::iterator_traits<Iterator>::value_type;
    using value_type = decltype(std::declval<wrapped_type>().value);
    using difference_type = typename std::iterator_traits<Iterator>::difference_type;
    // multi_index iterators are always const: these must match what
    // operator*/operator-> below actually return.
    using pointer = const value_type*;
    using reference = const value_type&;
    using iterator_category = typename std::iterator_traits<Iterator>::iterator_category;

    TimestampedIteratorWrapper() = default;
    TimestampedIteratorWrapper(Iterator iter) : iter_(std::move(iter)) {}
    
    // Unwrap to get the inner value
    reference operator*() const { return iter_->value; }
    pointer operator->() const { return &(iter_->value); }
    
    TimestampedIteratorWrapper& operator++() { ++iter_; return *this; }
    TimestampedIteratorWrapper operator++(int) { auto tmp = *this; ++iter_; return tmp; }
    TimestampedIteratorWrapper& operator--() { --iter_; return *this; }
    TimestampedIteratorWrapper operator--(int) { auto tmp = *this; --iter_; return tmp; }
    
    bool operator==(const TimestampedIteratorWrapper& other) const { return iter_ == other.iter_; }
    bool operator!=(const TimestampedIteratorWrapper& other) const { return iter_ != other.iter_; }
    
    // Access to underlying iterator for internal use
    Iterator base() const { return iter_; }
    
private:
    Iterator iter_;
};

}  // namespace detail

/// @brief MultiIndex LRU container
///
/// A container that provides LRU (Least Recently Used) eviction semantics
/// on top of boost::multi_index_container. The container automatically
/// manages a sequenced index to track access order.
///
/// @tparam Value The value type stored in the container
/// @tparam IndexSpecifierList boost::multi_index::indexed_by<...> specifying indices
/// @tparam Allocator Allocator type (defaults to std::allocator<Value>)
///
/// Example usage:
/// @code
/// struct MyValue {
///     std::string key;
///     int value;
/// };
///
/// struct KeyTag {};
///
/// using MyCache = multi_index_lru::Container<
///     MyValue,
///     boost::multi_index::indexed_by<
///         boost::multi_index::hashed_unique<
///             boost::multi_index::tag<KeyTag>,
///             boost::multi_index::member<MyValue, std::string, &MyValue::key>>>>;
///
/// MyCache cache(1000);  // Capacity of 1000 items
/// cache.emplace(MyValue{"key1", 42});
/// auto it = cache.find<KeyTag>("key1");
/// @endcode
template <typename Value, typename IndexSpecifierList, typename Allocator = std::allocator<Value>>
class Container {
public:
    using value_type = Value;
    using allocator_type = Allocator;
    using size_type = std::size_t;
    static constexpr size_type unlimited_node_pool = std::numeric_limits<size_type>::max();

    /// @brief Construct container with specified capacity
    /// @param max_size Maximum number of elements before LRU eviction
    explicit Container(size_type max_size)
        : Container(max_size, unlimited_node_pool) {}

    /// @brief Construct container with specified cache and retained-node capacities
    /// @param max_size Maximum number of elements before LRU eviction
    /// @param node_pool_capacity Maximum erased nodes retained for reuse; zero disables retention
    Container(size_type max_size, size_type node_pool_capacity)
        : max_size_(max_size), node_pool_capacity_(node_pool_capacity)
    {
        if (max_size_ == 0) {
            throw std::invalid_argument("Container capacity must be greater than 0");
        }
        reserve_indices(max_size_);
    }

    /// @brief Emplace a new element
    /// @param args Arguments forwarded to value constructor
    /// @return true if newly inserted, false if an existing element was refreshed
    template <typename... Args>
    bool emplace(Args&&... args) {
        return emplace_with_iterator(std::forward<Args>(args)...).second;
    }

    /// @brief Emplace a new element and return its iterator
    /// @param args Arguments forwarded to value constructor
    /// @return Pair of iterator and insertion status
    ///
    /// If an element with matching key(s) exists, it's moved to front (most recently used).
    /// If insertion would exceed capacity, the least recently used element is evicted.
    template <typename... Args>
    auto emplace_with_iterator(Args&&... args) {
        auto& seq_index = container_.template get<0>();

        std::pair<decltype(seq_index.begin()), bool> result;
        if constexpr (kCanReuseNodes) {
            if (!free_nodes_.empty()) {
                auto node = std::move(free_nodes_.back());
                free_nodes_.pop_back();

                node.value() = Value(std::forward<Args>(args)...);
                auto inserted = seq_index.insert(seq_index.begin(), std::move(node));
                result = {inserted.position, inserted.inserted};
                if (!inserted.inserted) {
                    free_nodes_.emplace_back(std::move(inserted.node));
                }
            } else {
                result = seq_index.emplace_front(std::forward<Args>(args)...);
            }
        } else {
            result = seq_index.emplace_front(std::forward<Args>(args)...);
        }

        if (!result.second) {
            seq_index.relocate(seq_index.begin(), result.first);
        } else if (seq_index.size() > max_size_) {
            if constexpr (kCanReuseNodes) {
                retain_node(seq_index.extract(std::prev(seq_index.end())));
            } else {
                seq_index.pop_back();
            }
        }
        return result;
    }

    /// @brief Insert a value (copy)
    /// @param value Value to insert
    /// @return true if newly inserted, false if existing element was refreshed
    bool insert(const Value& value) { return emplace(value); }

    /// @brief Insert a value (move)
    /// @param value Value to insert
    /// @return true if newly inserted, false if existing element was refreshed
    bool insert(Value&& value) { return emplace(std::move(value)); }

    /// @brief Move an already-located iterator to the front of the LRU order
    /// @tparam Iterator Iterator type from any index of this container
    /// @param it Iterator to refresh; end() is accepted and ignored
    ///
    /// Lets callers that already hold an iterator (e.g. after a conditional
    /// lookup) refresh recency without repeating the key search that find()
    /// performs internally.
    template <typename Iterator>
    void touch(Iterator it) {
        auto& seq_index = container_.template get<0>();
        auto seq_it = container_.template project<0>(it);
        if (seq_it != seq_index.end()) {
            seq_index.relocate(seq_index.begin(), seq_it);
        }
    }

    /// @brief Find element by key using specified index
    /// @tparam Tag Index tag type
    /// @tparam Key Key type (can often be deduced)
    /// @param key Key to search for
    /// @return Iterator to found element, or end() if not found
    ///
    /// Finding an element moves it to the front (most recently used).
    template <typename Tag, typename Key = void>
    auto find(const auto& key) {
        auto it = this->template find_no_update<Tag, Key>(key);
        touch(it);
        return it;
    }

    /// @brief Find element without updating LRU position
    /// @tparam Tag Index tag type
    /// @param key Key to search for
    /// @return Iterator to found element, or end() if not found
    template <typename Tag, typename Key = void>
    auto find_no_update(const auto& key) {
        return container_.template get<Tag>().find(key);
    }

    /// @brief Find element without updating LRU position (const overload)
    /// @tparam Tag Index tag type
    /// @param key Key to search for
    /// @return Iterator to found element, or end() if not found
    template <typename Tag, typename Key = void>
    auto find_no_update(const auto& key) const {
        return container_.template get<Tag>().find(key);
    }

    /// @brief Find range of elements with matching key (for non-unique indices)
    /// @tparam Tag Index tag type  
    /// @param key Key to search for
    /// @return Pair of iterators defining the range
    ///
    /// All elements in range are moved to front (most recently used).
    template <typename Tag, typename Key = void>
    auto equal_range(const auto& key) {
        auto [begin, end] = this->template equal_range_no_update<Tag, Key>(key);

        for (auto it = begin; it != end; ++it) {
            touch(it);
        }

        return std::pair{begin, end};
    }

    /// @brief Find range of elements without updating LRU position
    /// @tparam Tag Index tag type
    /// @param key Key to search for
    /// @return Pair of iterators defining the range
    template <typename Tag, typename Key = void>
    auto equal_range_no_update(const auto& key) {
        return container_.template get<Tag>().equal_range(key);
    }

    /// @brief Find range of elements without updating LRU position (const overload)
    /// @tparam Tag Index tag type
    /// @param key Key to search for
    /// @return Pair of iterators defining the range
    template <typename Tag, typename Key = void>
    auto equal_range_no_update(const auto& key) const {
        return container_.template get<Tag>().equal_range(key);
    }

    /// @brief Check if element exists by key
    /// @tparam Tag Index tag type
    /// @tparam Key Key type (can often be deduced)
    /// @param key Key to search for
    /// @return true if element exists
    ///
    /// This also refreshes the element's LRU position.
    template <typename Tag, typename Key = void>
    bool contains(const auto& key) {
        return this->template find<Tag, Key>(key) != container_.template get<Tag>().end();
    }

    /// @brief Check if element exists by key without updating LRU position
    /// @tparam Tag Index tag type
    /// @tparam Key Key type (can often be deduced)
    /// @param key Key to search for
    /// @return true if element exists
    template <typename Tag, typename Key = void>
    bool contains_no_update(const auto& key) const {
        return this->template find_no_update<Tag, Key>(key) != this->template end<Tag>();
    }

    /// @brief Erase element by key
    /// @tparam Tag Index tag type
    /// @tparam Key Key type (can often be deduced)
    /// @param key Key of element to erase
    /// @return true if element was erased, false if not found
    template <typename Tag, typename Key = void>
    bool erase(const auto& key) {
        auto it = this->template find_no_update<Tag, Key>(key);
        if (it == this->template end<Tag>()) {
            return false;
        }
        erase(it);
        return true;
    }

    /// @brief Erase an element and return the following iterator in the same index
    template <typename Iterator>
    auto erase(Iterator it) {
        auto& seq_index = container_.template get<0>();
        auto seq_it = container_.template project<0>(it);
        if (seq_it == seq_index.end()) {
            return it;
        }

        ++it;
        if constexpr (kCanReuseNodes) {
            retain_node(seq_index.extract(seq_it));
        } else {
            seq_index.erase(seq_it);
        }
        return it;
    }

    /// @brief Get current number of elements
    [[nodiscard]] size_type size() const noexcept { return container_.size(); }

    /// @brief Check if container is empty
    [[nodiscard]] bool empty() const noexcept { return container_.empty(); }

    /// @brief Get current capacity
    [[nodiscard]] size_type capacity() const noexcept { return max_size_; }

    /// @brief Set new capacity
    /// @param new_capacity New maximum size
    ///
    /// If new capacity is smaller than current size, LRU elements are evicted.
    void set_capacity(size_type new_capacity) {
        if (new_capacity == 0) {
            throw std::invalid_argument("Container capacity must be greater than 0");
        }
        if (new_capacity > max_size_) {
            reserve_indices(new_capacity);
        }
        max_size_ = new_capacity;
        if (container_.size() <= max_size_) {
            return;
        }

        shrink_to_fit();
        auto& seq_index = container_.template get<0>();
        while (container_.size() > max_size_) {
            seq_index.pop_back();
        }
    }

    /// @brief Release nodes retained for reuse
    void shrink_to_fit() { free_nodes_.clear(); }

    /// @brief Get the maximum number of nodes retained for reuse
    [[nodiscard]] size_type node_pool_capacity() const noexcept { return node_pool_capacity_; }

    /// @brief Get the current number of nodes retained for reuse
    [[nodiscard]] size_type node_pool_size() const noexcept { return free_nodes_.size(); }

    /// @brief Set the retained-node limit; zero disables node retention
    void set_node_pool_capacity(size_type new_capacity) {
        node_pool_capacity_ = new_capacity;
        if (free_nodes_.size() > node_pool_capacity_) {
            free_nodes_.resize(node_pool_capacity_);
        }
    }

    /// @brief Remove all elements, retaining reusable nodes when possible
    void clear() {
        if constexpr (kCanReuseNodes) {
            auto& seq_index = container_.template get<0>();
            const auto available = node_pool_capacity_ - free_nodes_.size();
            free_nodes_.reserve(free_nodes_.size() + std::min(available, container_.size()));
            while (!seq_index.empty()) {
                retain_node(seq_index.extract(std::prev(seq_index.end())));
            }
        } else {
            container_.clear();
        }
    }

    /// @brief Get end iterator for specified index
    /// @tparam Tag Index tag type
    template <typename Tag>
    [[nodiscard]] auto end() const {
        return container_.template get<Tag>().end();
    }

    /// @brief Get end iterator for specified index (non-const)
    template <typename Tag>
    [[nodiscard]] auto end() {
        return container_.template get<Tag>().end();
    }

    /// @brief Get begin iterator for sequenced (LRU) index
    /// @return Iterator to most recently used element
    [[nodiscard]] auto begin() const {
        return container_.template get<0>().begin();
    }

    /// @brief Get begin iterator for sequenced (LRU) index (non-const)
    [[nodiscard]] auto begin() {
        return container_.template get<0>().begin();
    }

    /// @brief Get end iterator for sequenced (LRU) index
    [[nodiscard]] auto end() const {
        return container_.template get<0>().end();
    }

    /// @brief Get end iterator for sequenced (LRU) index (non-const)
    [[nodiscard]] auto end() {
        return container_.template get<0>().end();
    }

    /// @brief Inspect the underlying boost::multi_index_container
    [[nodiscard]] const auto& get_container() const noexcept { return container_; }

    /// @deprecated Use unsafe_get_container() to acknowledge invariant bypass
    [[deprecated("mutable raw access bypasses LRU and node-pool invariants; use unsafe_get_container()")]]
    [[nodiscard]] auto& get_container() noexcept { return container_; }

    /// @brief Mutably access the underlying container
    /// @warning Mutations can bypass recency tracking and node reuse. The caller must preserve all container invariants.
    [[nodiscard]] auto& unsafe_get_container() noexcept { return container_; }

    /// @brief Inspect a specific index by tag
    template <typename Tag>
    [[nodiscard]] const auto& get_index() const noexcept { return container_.template get<Tag>(); }

    /// @deprecated Use unsafe_get_index() to acknowledge invariant bypass
    template <typename Tag>
    [[deprecated("mutable raw access bypasses LRU and node-pool invariants; use unsafe_get_index()")]]
    [[nodiscard]] auto& get_index() { return container_.template get<Tag>(); }

    /// @brief Mutably access a specific index by tag
    /// @warning Mutations can bypass recency tracking and node reuse. The caller must preserve all container invariants.
    template <typename Tag>
    [[nodiscard]] auto& unsafe_get_index() { return container_.template get<Tag>(); }

    /// @brief Inspect the sequenced (LRU) index
    [[nodiscard]] const auto& get_sequenced() const noexcept { return container_.template get<0>(); }

    /// @deprecated Use unsafe_get_sequenced() to acknowledge invariant bypass
    [[deprecated("mutable raw access bypasses LRU and node-pool invariants; use unsafe_get_sequenced()")]]
    [[nodiscard]] auto& get_sequenced() { return container_.template get<0>(); }

    /// @brief Mutably access the sequenced (LRU) index
    /// @warning Reordering or erasing directly can violate recency and node-pool invariants.
    [[nodiscard]] auto& unsafe_get_sequenced() { return container_.template get<0>(); }

private:
    using ExtendedIndexSpecifierList = detail::add_seq_index_t<IndexSpecifierList>;

    using BoostContainer = boost::multi_index::multi_index_container<
        Value,
        ExtendedIndexSpecifierList,
        Allocator>;

    static constexpr bool kCanReuseNodes = std::is_assignable_v<Value&, Value>;

    void reserve_indices(size_type n) {
        detail::reserve_supported_indices(
            container_, n,
            std::make_index_sequence<detail::real_index_count_v<ExtendedIndexSpecifierList>>{});
    }

    void retain_node(typename BoostContainer::node_type node) {
        if (free_nodes_.size() < node_pool_capacity_) {
            free_nodes_.emplace_back(std::move(node));
        }
    }

    /// @pre The container is not empty
    [[nodiscard]] auto find_last_accessed_no_update() const {
        return std::prev(container_.template get<0>().end());
    }

    BoostContainer container_;
    size_type max_size_;
    size_type node_pool_capacity_;
    std::vector<typename BoostContainer::node_type> free_nodes_;

    template <typename V, typename I, typename A, typename C>
    friend class ExpirableContainer;
};

}  // namespace multi_index_lru
