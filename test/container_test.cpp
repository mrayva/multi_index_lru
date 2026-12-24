#include <multi_index_lru/container.hpp>

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <type_traits>

#include <gtest/gtest.h>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>

namespace {

class LRUUsersTest : public ::testing::Test {
protected:
    struct IdTag {};
    struct EmailTag {};
    struct NameTag {};

    struct User {
        int id;
        std::string email;
        std::string name;

        bool operator==(const User& other) const {
            return id == other.id && email == other.email && name == other.name;
        }
    };

    using UserCache = multi_index_lru::Container<
        User,
        boost::multi_index::indexed_by<
            boost::multi_index::ordered_unique<
                boost::multi_index::tag<IdTag>,
                boost::multi_index::member<User, int, &User::id>>,
            boost::multi_index::ordered_unique<
                boost::multi_index::tag<EmailTag>,
                boost::multi_index::member<User, std::string, &User::email>>,
            boost::multi_index::ordered_non_unique<
                boost::multi_index::tag<NameTag>,
                boost::multi_index::member<User, std::string, &User::name>>>>;
};

TEST_F(LRUUsersTest, BasicOperations) {
    UserCache cache(3);  // capacity == 3

    // Test insertion
    EXPECT_TRUE(cache.emplace(User{1, "alice@test.com", "Alice"}));
    auto [bob, inserted] = cache.emplace_with_iterator(User{2, "bob@test.com", "Bob"});
    EXPECT_TRUE(inserted);
    EXPECT_EQ(bob->id, 2);
    cache.emplace(User{3, "charlie@test.com", "Charlie"});

    EXPECT_EQ(cache.size(), 3);

    // Test find by id
    auto by_id = cache.find<IdTag>(1);
    ASSERT_NE(by_id, cache.end<IdTag>());
    EXPECT_EQ(by_id->name, "Alice");

    // Test find by email
    auto by_email = cache.find<EmailTag>(std::string("bob@test.com"));
    ASSERT_NE(by_email, cache.end<EmailTag>());
    EXPECT_EQ(by_email->id, 2);

    // Test find by name
    auto by_name = cache.find<NameTag>(std::string("Charlie"));
    ASSERT_NE(by_name, cache.end<NameTag>());
    EXPECT_EQ(by_name->email, "charlie@test.com");

    // Test template find method
    auto it = cache.find<EmailTag>(std::string("alice@test.com"));
    EXPECT_NE(it, cache.end<EmailTag>());
}

TEST_F(LRUUsersTest, LRUEviction) {
    UserCache cache(3);

    cache.emplace(User{1, "alice@test.com", "Alice"});
    cache.emplace(User{2, "bob@test.com", "Bob"});
    cache.emplace(User{3, "charlie@test.com", "Charlie"});

    // Access Alice and Charlie to make them recently used
    cache.find<IdTag>(1);
    cache.find<IdTag>(3);

    // Add fourth element - Bob should be evicted
    cache.emplace(User{4, "david@test.com", "David"});

    EXPECT_FALSE(cache.contains<IdTag>(2));  // Bob evicted
    EXPECT_TRUE(cache.contains<IdTag>(1));   // Alice remains
    EXPECT_TRUE(cache.contains<IdTag>(3));   // Charlie remains
    EXPECT_TRUE(cache.contains<IdTag>(4));   // David added
}

TEST_F(LRUUsersTest, SetCapacity) {
    UserCache cache(5);

    cache.emplace(User{1, "a@test.com", "A"});
    cache.emplace(User{2, "b@test.com", "B"});
    cache.emplace(User{3, "c@test.com", "C"});
    cache.emplace(User{4, "d@test.com", "D"});
    cache.emplace(User{5, "e@test.com", "E"});

    EXPECT_EQ(cache.size(), 5);

    // Reduce capacity - oldest elements should be evicted
    cache.set_capacity(2);
    EXPECT_EQ(cache.size(), 2);
    EXPECT_EQ(cache.capacity(), 2);
}

TEST_F(LRUUsersTest, Clear) {
    UserCache cache(3);
    cache.emplace(User{1, "a@test.com", "A"});
    cache.emplace(User{2, "b@test.com", "B"});

    EXPECT_FALSE(cache.empty());
    cache.clear();
    EXPECT_TRUE(cache.empty());
    EXPECT_EQ(cache.size(), 0);
}

TEST_F(LRUUsersTest, CapacityValidation) {
    EXPECT_THROW((UserCache{0}), std::invalid_argument);

    UserCache cache(2);
    EXPECT_THROW(cache.set_capacity(0), std::invalid_argument);
}

TEST_F(LRUUsersTest, Erase) {
    UserCache cache(3);
    cache.emplace(User{1, "a@test.com", "A"});
    cache.emplace(User{2, "b@test.com", "B"});

    EXPECT_TRUE(cache.erase<IdTag>(1));
    EXPECT_EQ(cache.size(), 1);
    EXPECT_FALSE(cache.contains<IdTag>(1));
    EXPECT_TRUE(cache.contains<IdTag>(2));

    // Erase non-existent
    EXPECT_FALSE(cache.erase<IdTag>(999));
}

TEST_F(LRUUsersTest, EraseLastElementReportsSuccess) {
    UserCache cache(1);
    cache.emplace(User{1, "a@test.com", "A"});

    EXPECT_TRUE(cache.erase<IdTag>(1));
    EXPECT_TRUE(cache.empty());
}

TEST_F(LRUUsersTest, EraseIteratorReturnsNext) {
    UserCache cache(3);
    cache.emplace(User{1, "a@test.com", "A"});
    cache.emplace(User{2, "b@test.com", "B"});

    auto next = cache.erase(cache.find_no_update<IdTag>(1));
    ASSERT_NE(next, cache.end<IdTag>());
    EXPECT_EQ(next->id, 2);
}

TEST_F(LRUUsersTest, ContainsNoUpdateDoesNotRefreshLru) {
    UserCache cache(2);
    cache.emplace(User{1, "a@test.com", "A"});
    cache.emplace(User{2, "b@test.com", "B"});

    EXPECT_TRUE(cache.contains_no_update<IdTag>(1));
    EXPECT_FALSE(cache.contains_no_update<IdTag>(999));

    // contains_no_update must not affect recency; id=1 remains LRU and gets evicted.
    cache.emplace(User{3, "c@test.com", "C"});

    EXPECT_FALSE(cache.contains_no_update<IdTag>(1));
    EXPECT_TRUE(cache.contains_no_update<IdTag>(2));
    EXPECT_TRUE(cache.contains_no_update<IdTag>(3));
}

TEST_F(LRUUsersTest, RawAccessBoundary) {
    UserCache cache(2);
    cache.emplace(User{1, "a@test.com", "A"});

    const auto& const_cache = cache;
    static_assert(std::is_const_v<std::remove_reference_t<decltype(const_cache.get_container())>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(const_cache.get_index<IdTag>())>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(const_cache.get_sequenced())>>);

    auto& unsafe_container = cache.unsafe_get_container();
    auto& unsafe_index = cache.unsafe_get_index<IdTag>();
    auto& unsafe_sequence = cache.unsafe_get_sequenced();

    EXPECT_EQ(unsafe_container.size(), 1);
    EXPECT_EQ(unsafe_index.size(), 1);
    EXPECT_EQ(unsafe_sequence.size(), 1);
}

class ProductsTest : public ::testing::Test {
protected:
    struct SkuTag {};
    struct NameTag {};

    struct Product {
        std::string sku;
        std::string name;
        double price;

        bool operator==(const Product& other) const {
            return sku == other.sku && name == other.name && price == other.price;
        }
    };

    using ProductCache = multi_index_lru::Container<
        Product,
        boost::multi_index::indexed_by<
            boost::multi_index::ordered_unique<
                boost::multi_index::tag<SkuTag>,
                boost::multi_index::member<Product, std::string, &Product::sku>>,
            boost::multi_index::ordered_unique<
                boost::multi_index::tag<NameTag>,
                boost::multi_index::member<Product, std::string, &Product::name>>>>;
};

TEST_F(ProductsTest, BasicProductOperations) {
    ProductCache cache(2);

    cache.emplace(Product{"A1", "Laptop", 999.99});
    cache.emplace(Product{"A2", "Mouse", 29.99});

    auto laptop = cache.find<SkuTag>(std::string("A1"));
    ASSERT_NE(laptop, cache.end<SkuTag>());
    EXPECT_EQ(laptop->name, "Laptop");
}

TEST_F(ProductsTest, ProductEviction) {
    ProductCache cache(2);

    cache.emplace(Product{"A1", "Laptop", 999.99});
    cache.emplace(Product{"A2", "Mouse", 29.99});

    // A1 was used, so A2 should be ousted when adding A3
    cache.find<SkuTag>(std::string("A1"));
    cache.emplace(Product{"A3", "Keyboard", 79.99});

    EXPECT_TRUE(cache.contains<SkuTag>(std::string("A1")));   // used
    EXPECT_TRUE(cache.contains<SkuTag>(std::string("A3")));   // new
    EXPECT_FALSE(cache.contains<SkuTag>(std::string("A2")));  // ousted

    EXPECT_NE(cache.find<NameTag>(std::string("Keyboard")), cache.end<NameTag>());
    EXPECT_EQ(cache.find<NameTag>(std::string("Mouse")), cache.end<NameTag>());
}

TEST_F(ProductsTest, EqualRangeNoUpdateConstOverload) {
    ProductCache cache(3);
    cache.emplace(Product{"A1", "Laptop", 999.99});
    cache.emplace(Product{"A2", "Mouse", 29.99});

    const auto& const_cache = cache;
    auto [begin, end] = const_cache.equal_range_no_update<NameTag>(std::string("Laptop"));
    ASSERT_NE(begin, end);
    EXPECT_EQ(begin->sku, "A1");
}

struct AllocationCounter {
    static inline std::size_t allocations = 0;
};

template <typename T>
struct CountingAllocator {
    using value_type = T;

    CountingAllocator() = default;

    template <typename U>
    CountingAllocator(const CountingAllocator<U>&) noexcept {}

    [[nodiscard]] T* allocate(std::size_t count) {
        ++AllocationCounter::allocations;
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* ptr, std::size_t count) noexcept {
        std::allocator<T>{}.deallocate(ptr, count);
    }

    template <typename U>
    bool operator==(const CountingAllocator<U>&) const noexcept { return true; }
};

TEST_F(ProductsTest, ReusesExtractedNodes) {
    using CountingCache = multi_index_lru::Container<
        Product,
        boost::multi_index::indexed_by<boost::multi_index::ordered_unique<
            boost::multi_index::tag<SkuTag>,
            boost::multi_index::member<Product, std::string, &Product::sku>>>,
        CountingAllocator<Product>>;

    AllocationCounter::allocations = 0;
    CountingCache cache(2);
    for (int i = 0; i < 20; ++i) {
        cache.emplace(Product{"A" + std::to_string(i), "P", 1.0});
    }
    const auto allocations_after_warmup = AllocationCounter::allocations;

    cache.clear();
    for (int i = 20; i < 40; ++i) {
        cache.emplace(Product{"A" + std::to_string(i), "P", 1.0});
    }

    EXPECT_EQ(AllocationCounter::allocations, allocations_after_warmup);
    cache.shrink_to_fit();
}

TEST_F(ProductsTest, ConfiguresRetainedNodePool) {
    ProductCache cache(4, 1);
    EXPECT_EQ(cache.node_pool_capacity(), 1);
    EXPECT_EQ(cache.node_pool_size(), 0);

    cache.emplace(Product{"A1", "One", 1.0});
    cache.emplace(Product{"A2", "Two", 2.0});
    cache.clear();
    EXPECT_EQ(cache.node_pool_size(), 1);

    cache.set_node_pool_capacity(0);
    EXPECT_EQ(cache.node_pool_capacity(), 0);
    EXPECT_EQ(cache.node_pool_size(), 0);
    cache.emplace(Product{"A3", "Three", 3.0});
    cache.erase<SkuTag>(std::string{"A3"});
    EXPECT_EQ(cache.node_pool_size(), 0);
}

TEST_F(ProductsTest, DefaultNodePoolPreservesUnboundedRetention) {
    ProductCache cache(2);
    EXPECT_EQ(cache.node_pool_capacity(), ProductCache::unlimited_node_pool);

    cache.set_capacity(5);
    EXPECT_EQ(cache.node_pool_capacity(), ProductCache::unlimited_node_pool);

    cache.set_node_pool_capacity(1);
    cache.set_capacity(3);
    EXPECT_EQ(cache.node_pool_capacity(), 1);
}

// Shrinking capacity evicts the excess elements directly and discards any
// already-retained free nodes rather than feeding them back into the pool.
// This matches upstream userver's set_capacity(), which evicts via a plain
// extract-and-discard once the container is already over its new limit
// instead of growing the pool during a shrink. Pinned here as a regression
// test since no other test exercises node_pool_size() across a shrink.
TEST_F(ProductsTest, ShrinkingCapacityDiscardsRetainedNodePool) {
    ProductCache cache(4, ProductCache::unlimited_node_pool);

    cache.emplace(Product{"A1", "One", 1.0});
    cache.emplace(Product{"A2", "Two", 2.0});
    cache.erase<SkuTag>(std::string{"A2"});
    EXPECT_EQ(cache.node_pool_size(), 1);

    cache.emplace(Product{"A3", "Three", 3.0});
    cache.emplace(Product{"A4", "Four", 4.0});
    cache.emplace(Product{"A5", "Five", 5.0});
    EXPECT_EQ(cache.size(), 4);

    // Shrinking below the current size clears the pool up front and evicts
    // the overflow without retaining those nodes either.
    cache.set_capacity(2);
    EXPECT_EQ(cache.size(), 2);
    EXPECT_EQ(cache.node_pool_size(), 0);
}

TEST(ContainerTest, SupportsNonAssignableValues) {
    struct IdTag {};
    struct Value {
        const int id;
    };

    using Cache = multi_index_lru::Container<
        Value,
        boost::multi_index::indexed_by<boost::multi_index::ordered_unique<
            boost::multi_index::tag<IdTag>,
            boost::multi_index::member<Value, const int, &Value::id>>>>;

    Cache cache(1);
    cache.emplace(Value{1});
    cache.emplace(Value{2});

    EXPECT_FALSE(cache.contains_no_update<IdTag>(1));
    EXPECT_TRUE(cache.contains_no_update<IdTag>(2));
}

TEST(HashedIndexTest, SimpleUsage) {
    struct MyValueT {
        std::string key;
        int val;
    };

    struct MyTag {};

    MyValueT my_value{"some_key", 1};

    using MyLruCache = multi_index_lru::Container<
        MyValueT,
        boost::multi_index::indexed_by<boost::multi_index::hashed_unique<
            boost::multi_index::tag<MyTag>,
            boost::multi_index::member<MyValueT, std::string, &MyValueT::key>>>>;

    MyLruCache cache(1000);  // Capacity of 1000 items
    cache.insert(my_value);
    auto it = cache.find<MyTag>(std::string("some_key"));
    EXPECT_NE(it, cache.end<MyTag>());
}

TEST(IterationTest, IterateInLRUOrder) {
    struct Item {
        int id;
        std::string name;
    };

    struct IdTag {};

    using Cache = multi_index_lru::Container<
        Item,
        boost::multi_index::indexed_by<
            boost::multi_index::ordered_unique<
                boost::multi_index::tag<IdTag>,
                boost::multi_index::member<Item, int, &Item::id>>>>;

    Cache cache(3);
    cache.emplace(Item{1, "first"});
    cache.emplace(Item{2, "second"});
    cache.emplace(Item{3, "third"});

    // Access in specific order: 2, 1
    cache.find<IdTag>(2);
    cache.find<IdTag>(1);

    // Iterate - should be in LRU order (most recent first)
    std::vector<int> order;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        order.push_back(it->id);
    }

    EXPECT_EQ(order[0], 1);  // most recent
    EXPECT_EQ(order[1], 2);
    EXPECT_EQ(order[2], 3);  // least recent
}

struct ReserveTag {};
struct ReserveItem {
    int id;
};
using ReserveCache = multi_index_lru::Container<
    ReserveItem,
    boost::multi_index::indexed_by<boost::multi_index::hashed_unique<
        boost::multi_index::tag<ReserveTag>,
        boost::multi_index::member<ReserveItem, int, &ReserveItem::id>>>>;

TEST(ReserveTest, EffectivelyUnlimitedCapacityDoesNotAllocateForItUpFront) {
    for (const std::size_t capacity : {std::size_t{1} << 40, std::size_t{1} << 62}) {
        ReserveCache cache(capacity);
        EXPECT_EQ(cache.capacity(), capacity);
        EXPECT_TRUE(cache.emplace(ReserveItem{1}));
        EXPECT_TRUE(cache.contains<ReserveTag>(1));
    }
}

TEST(ReserveTest, GrowingCapacityReservesForTheNewSize) {
    ReserveCache cache(4);
    cache.set_capacity(10000);
    const auto& index = std::as_const(cache).get_index<ReserveTag>();
    const auto buckets = index.bucket_count();
    EXPECT_GE(buckets, 10000u);
    for (int i = 0; i < 10000; ++i) {
        cache.emplace(ReserveItem{i});
    }
    EXPECT_EQ(index.bucket_count(), buckets);
}

}  // namespace
