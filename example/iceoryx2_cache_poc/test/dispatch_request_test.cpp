// Tests dispatch_request() (server_dispatch.hpp) end to end: a real iceoryx2
// Client and Server pair, both created within this test process on a
// dedicated service name (distinct from poc::kServiceName, so this never
// collides with a running demo daemon), plus a real NatsBridge. There's no
// way to construct a standalone/fake iceoryx2 ActiveRequest -- it can only
// come from a Server that actually received a RequestMut over real IPC -- so
// this is an integration test, not a hermetic unit test.
//
// Also covers KeyOperationQueue (per-key request serialization): a GET
// racing a concurrent PUT for the same key must not return a stale value
// once the PUT has landed, and concurrent GET-misses on the same key must
// coalesce into a single NATS fetch rather than each firing their own.
//
// Excluded from the dependency-free poc-unit-tests CI job (this target only
// exists when POC_ENABLE_NATS_READTHROUGH=ON, which that job doesn't set).
// Needs the same local NATS server + buckets as the rest of the NATS-backed
// POC -- see README.md "Read-through / write-through over NATS" > "Setup".
#include "../src/server_dispatch.hpp"

#include "iox2/iceoryx2.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace poc {
namespace {

constexpr auto kTestServiceName = "multi_index_lru/cache/rpc/dispatch_request_test";
// Comfortably above the deepest any other test in this file pushes for a
// single key (2), while still small enough that
// KeyQueueBackpressureRejectsRequestsBeyondPerKeyDepthLimit below can
// exceed it without needing an unwieldy number of requests.
constexpr std::size_t kKeyQueueDepth = 8;

using NodeType = iox2::Node<iox2::ServiceType::Ipc>;
using ServerType = iox2::Server<iox2::ServiceType::Ipc, iox2::bb::Slice<std::uint8_t>, void, iox2::bb::Slice<std::uint8_t>,
                                 void>;
using ClientType = iox2::Client<iox2::ServiceType::Ipc, iox2::bb::Slice<std::uint8_t>, void, iox2::bb::Slice<std::uint8_t>,
                                 void>;
using PendingResponseType = iox2::PendingResponse<iox2::ServiceType::Ipc, iox2::bb::Slice<std::uint8_t>, void,
                                                    iox2::bb::Slice<std::uint8_t>, void>;

std::vector<std::uint8_t> bytes(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

std::string str(const std::vector<std::uint8_t>& b) {
    return std::string(b.begin(), b.end());
}

struct FoundAllWithKeysEntry {
    std::string key;
    std::string value;
};

// Decodes a GetAll(prefix)+Ok response body (see cache_service.hpp's
// "GetAll(prefix)+Ok" wire format comment). Asserts status == Ok first --
// callers that expect NotFound/Error check that separately via a plain
// wire::Reader, same as every other test in this file.
std::pair<std::vector<FoundAllWithKeysEntry>, bool> decode_found_all_with_keys(
    const std::vector<std::uint8_t>& response_bytes) {
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    const auto count = r.u32();
    const bool truncated = r.u8() != 0;
    std::vector<FoundAllWithKeysEntry> entries;
    entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        auto key = r.str();
        auto value = str(r.bytes(r.u32()));
        entries.push_back({std::move(key), std::move(value)});
    }
    return {std::move(entries), truncated};
}

class DispatchRequestTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        nats_ = std::make_unique<NatsBridge>("127.0.0.1", 4222);

        // Cross-daemon coherence: watch both buckets for the whole test
        // suite's lifetime, same as server_readthrough.cpp's main() does at
        // startup. Every test's pump_server() drains and applies whatever
        // showed up, so this doubles as a regression check that a daemon's
        // own writes (across all the other tests in this file) never
        // spuriously self-invalidate -- see OwnWriteDoesNotSelfInvalidate
        // below for the direct version of that check.
        auto on_kv_change = [](const nats_asio::kv_entry& entry) {
            const auto cache_kind = (entry.bucket == kNameBucket)  ? CacheKind::Name
                                     : (entry.bucket == kIdBucket) ? CacheKind::Id
                                                                     : CacheKind::Security;
            invalidations_.push(cache_kind, entry.key, entry.revision,
                                 std::vector<std::uint8_t>(entry.value.begin(), entry.value.end()),
                                 entry.op == nats_asio::kv_entry::operation::put);
        };
        nats_->watch(kNameBucket, on_kv_change);
        nats_->watch(kIdBucket, on_kv_change);
        nats_->watch(kSecurityBucket, on_kv_change);

        node_.emplace(iox2::NodeBuilder().create<iox2::ServiceType::Ipc>().value());

        // max_active_requests_per_client above iceoryx2-cxx's own default
        // (4) -- KeyQueueBackpressureRejectsRequestsBeyondPerKeyDepthLimit
        // below keeps kKeyQueueDepth + 3 requests in flight on this same
        // client at once to observe the backpressure rejection itself, not
        // iceoryx2's own separate concurrency ceiling (see README.md "Load
        // testing" for how that ceiling was found in the first place).
        auto service = node_->service_builder(iox2::ServiceName::create(kTestServiceName).value())
                           .request_response<iox2::bb::Slice<std::uint8_t>, iox2::bb::Slice<std::uint8_t>>()
                           .max_active_requests_per_client(kKeyQueueDepth + 8)
                           .open_or_create()
                           .value();

        server_.emplace(service.server_builder()
                             .initial_max_slice_len(256)
                             .allocation_strategy(iox2::AllocationStrategy::PowerOfTwo)
                             .create()
                             .value());
        client_.emplace(service.client_builder()
                             .initial_max_slice_len(256)
                             .allocation_strategy(iox2::AllocationStrategy::PowerOfTwo)
                             .create()
                             .value());
    }

    static void TearDownTestSuite() {
        client_.reset();
        server_.reset();
        node_.reset();
        nats_.reset();
    }

    void SetUp() override {
        // A TTL long enough that none of these tests (none of which run
        // anywhere close to a minute) could ever expire an entry
        // incidentally -- TTL expiration itself is covered by
        // handle_request_local_test.cpp's HandleRequestLocalTtlTest.
        name_cache_.emplace(100, std::chrono::minutes(1));
        id_cache_.emplace(100, std::chrono::minutes(1));
        security_cache_.emplace(100, std::chrono::minutes(1));
    }

    // One iteration of what server_readthrough.cpp's main loop does: drain
    // completions, apply any pending kv_watch invalidations, then dispatch
    // every currently-pending new request.
    void pump_server() {
        process_nats_events(*name_cache_, *id_cache_, *security_cache_, revisions_, completions_, invalidations_,
                            key_queue_, prewarm_deadline_);
        while (true) {
            auto active_request_opt = server_->receive().value();
            if (!active_request_opt.has_value()) {
                break;
            }
            const auto& payload = active_request_opt->payload();
            std::vector<std::uint8_t> request_bytes(payload.data(), payload.data() + payload.number_of_bytes());
            dispatch_request(*name_cache_, *id_cache_, *security_cache_, *nats_, kNameBucket, kIdBucket,
                              kSecurityBucket, completions_, key_queue_, allow_writes_, max_getall_results_,
                              std::move(active_request_opt.value()), request_bytes.data(), request_bytes.size());
        }
    }

    auto send_request(const std::vector<std::uint8_t>& request_bytes) {
        auto request = client_->loan_slice_uninit(request_bytes.size()).value();
        auto initialized = request.write_from_fn([&](auto byte_idx) { return request_bytes[byte_idx]; });
        return send(std::move(initialized)).value();
    }

    // Sends a request and pumps the server (with a short sleep between
    // attempts) until a response arrives or 5s elapse.
    template <typename PendingResponse>
    std::vector<std::uint8_t> wait_for_response(PendingResponse& pending) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            pump_server();
            auto response = pending.receive().value();
            if (response.has_value()) {
                const auto& payload = response->payload();
                return std::vector<std::uint8_t>(payload.data(), payload.data() + payload.number_of_bytes());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        throw std::runtime_error("wait_for_response: no response within deadline");
    }

    std::vector<std::uint8_t> round_trip(const std::vector<std::uint8_t>& request_bytes) {
        auto pending = send_request(request_bytes);
        return wait_for_response(pending);
    }

    static std::unique_ptr<NatsBridge> nats_;
    static std::optional<NodeType> node_;
    static std::optional<ServerType> server_;
    static std::optional<ClientType> client_;

    std::optional<NameCache> name_cache_;
    std::optional<IdCache> id_cache_;
    std::optional<SecurityCache> security_cache_;
    CompletionQueue completions_;
    KeyOperationQueue key_queue_{kKeyQueueDepth};
    // true by default so every existing Put/Erase test in this file is
    // unaffected -- ReadOnlyModeTest below is the one that flips it.
    bool allow_writes_ = true;
    // Already in the past by default, so apply_pending_invalidations() is a
    // no-op prewarm-wise and every existing test in this file (none of
    // which care about prewarming) gets the plain eviction behavior they
    // were written against. PrewarmTest below sets this to a future
    // deadline to exercise the prewarm path instead.
    std::chrono::steady_clock::time_point prewarm_deadline_ = std::chrono::steady_clock::now() - std::chrono::hours(1);
    // Same default server_readthrough.cpp's --max-getall-results uses.
    // GetAllPrefixTruncatesAtMaxResults below lowers it to exercise
    // truncation without needing to seed 100+ keys.
    std::size_t max_getall_results_ = 100;
    // Per-test, unlike invalidations_ -- each test's caches are freshly
    // reset in SetUp(), so there's nothing to gain from remembering
    // revisions across tests, and keeping it per-test avoids one test's
    // recorded revision suppressing another test's genuinely-new event.
    RevisionTracker revisions_;

    // Static: populated by the single watch subscription set up once in
    // SetUpTestSuite(), which outlives every individual test.
    static InvalidationQueue invalidations_;
};

std::unique_ptr<NatsBridge> DispatchRequestTest::nats_;
std::optional<NodeType> DispatchRequestTest::node_;
std::optional<ServerType> DispatchRequestTest::server_;
std::optional<ClientType> DispatchRequestTest::client_;
InvalidationQueue DispatchRequestTest::invalidations_;

TEST_F(DispatchRequestTest, LocalHitRespondsWithoutTouchingNats) {
    name_cache_->emplace(NameEntry{"alice", bytes("A")});

    auto response_bytes = round_trip(encode_get(wire::KeyKind::Name, "alice", 0));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r.remaining()), "A");
    EXPECT_EQ(completions_.size(), 0u) << "a local hit must never touch the completion queue";
}

TEST_F(DispatchRequestTest, LocalMissReadsThroughToNatsAndPopulatesCache) {
    nats_->erase(kNameBucket, "readthrough_test");
    ASSERT_TRUE(nats_->put(kNameBucket, "readthrough_test", bytes("from-nats")).first);

    auto response_bytes = round_trip(encode_get(wire::KeyKind::Name, "readthrough_test", 0));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r.remaining()), "from-nats");

    auto it = name_cache_->find<NameTag>("readthrough_test");
    ASSERT_NE(it, name_cache_->end<NameTag>());
    EXPECT_EQ(str(it->record), "from-nats");

    nats_->erase(kNameBucket, "readthrough_test");
}

TEST_F(DispatchRequestTest, GetOfKeyMissingFromBothLayersReturnsNotFound) {
    nats_->erase(kIdBucket, "999999");
    auto response_bytes = round_trip(encode_get(wire::KeyKind::Id, "", 999999));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);
}

TEST_F(DispatchRequestTest, PutIsWriteThroughAndAppliesOnCompletion) {
    nats_->erase(kIdBucket, "42");

    auto response_bytes = round_trip(encode_put(wire::KeyKind::Id, "", 42, bytes("write-through-value")));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);

    // Confirm it's really in NATS, not just the local cache.
    auto nats_result = nats_->get(kIdBucket, "42");
    ASSERT_EQ(nats_result.result, NatsResult::Ok);
    EXPECT_EQ(str(nats_result.value), "write-through-value");

    auto it = id_cache_->find<IdTag>(42);
    ASSERT_NE(it, id_cache_->end<IdTag>());
    EXPECT_EQ(str(it->record), "write-through-value");

    nats_->erase(kIdBucket, "42");
}

TEST_F(DispatchRequestTest, EraseIsWriteThroughAndAppliesOnCompletion) {
    ASSERT_TRUE(nats_->put(kNameBucket, "erase_test", bytes("x")).first);
    name_cache_->emplace(NameEntry{"erase_test", bytes("x")});

    auto response_bytes = round_trip(encode_erase(wire::KeyKind::Name, "erase_test", 0));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);

    EXPECT_EQ(nats_->get(kNameBucket, "erase_test").result, NatsResult::NotFound);

    // Not gone from the local cache entirely: an ERASE now leaves a
    // negative-cache entry (see NegativeCache tests below) so the next GET
    // for this key doesn't cost another NATS round trip.
    auto it = name_cache_->find<NameTag>("erase_test");
    ASSERT_NE(it, name_cache_->end<NameTag>());
    EXPECT_FALSE(it->found);
}

TEST_F(DispatchRequestTest, MalformedRequestRespondsWithErrorWithinOnePump) {
    // Op::Get, KeyKind::Name, then a length prefix claiming ~2GB with no
    // actual bytes behind it -- same shape used to verify the real servers
    // survive a malformed request.
    std::vector<std::uint8_t> garbage{static_cast<std::uint8_t>(wire::Op::Get),
                                       static_cast<std::uint8_t>(wire::KeyKind::Name), 0xFF, 0xFF, 0xFF, 0x7F};
    auto pending = send_request(garbage);

    pump_server();  // a malformed request must respond synchronously within this one pump
    EXPECT_EQ(completions_.size(), 0u);

    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "malformed request should have responded within a single pump";
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Error);
}

TEST_F(DispatchRequestTest, InFlightMissDoesNotBlockAConcurrentLocalHit) {
    name_cache_->emplace(NameEntry{"already_cached", bytes("cached-value")});

    nats_->erase(kNameBucket, "blocking_check");
    ASSERT_TRUE(nats_->put(kNameBucket, "blocking_check", bytes("from-nats")).first);

    // Dispatch the miss and pump exactly once -- it must be deferred, not
    // yet answered, proving dispatch_request() itself didn't block on NATS.
    auto miss_pending = send_request(encode_get(wire::KeyKind::Name, "blocking_check", 0));
    pump_server();
    EXPECT_FALSE(miss_pending.receive().value().has_value())
        << "the miss should still be in flight to NATS, not answered yet";

    // A completely unrelated local hit must still work immediately, proving
    // the in-flight miss above isn't holding up other requests.
    auto hit_bytes = round_trip(encode_get(wire::KeyKind::Name, "already_cached", 0));
    wire::Reader hit_r(hit_bytes.data(), hit_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(hit_r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(hit_r.remaining()), "cached-value");

    // Let the original miss finish too, so it doesn't leak into other tests.
    auto miss_bytes = wait_for_response(miss_pending);
    wire::Reader miss_r(miss_bytes.data(), miss_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(miss_r.u8()), wire::Status::Ok);

    nats_->erase(kNameBucket, "blocking_check");
}

// --- Read-only by default: --allow-writes/MIL_ALLOW_WRITES -----------------

TEST_F(DispatchRequestTest, PutIsRejectedWithReadOnlyStatusWhenWritesAreDisabled) {
    allow_writes_ = false;
    nats_->erase(kNameBucket, "readonly_put_test");

    auto pending = send_request(encode_put(wire::KeyKind::Name, "readonly_put_test", 0, bytes("x")));
    pump_server();  // rejection is synchronous -- must resolve within a single pump, no NATS round trip

    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "a rejected write must resolve immediately, not dispatch to NATS";
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::ReadOnly);
    EXPECT_EQ(completions_.size(), 0u) << "a rejected write must never touch the completion queue";

    // And NATS must be genuinely untouched -- not just the response saying so.
    EXPECT_EQ(nats_->get(kNameBucket, "readonly_put_test").result, NatsResult::NotFound);
}

TEST_F(DispatchRequestTest, EraseIsRejectedWithReadOnlyStatusWhenWritesAreDisabled) {
    ASSERT_TRUE(nats_->put(kNameBucket, "readonly_erase_test", bytes("x")).first);
    allow_writes_ = false;

    auto pending = send_request(encode_erase(wire::KeyKind::Name, "readonly_erase_test", 0));
    pump_server();

    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value());
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::ReadOnly);
    EXPECT_EQ(completions_.size(), 0u);

    // Untouched in NATS -- the key set up above must still be there.
    EXPECT_EQ(nats_->get(kNameBucket, "readonly_erase_test").result, NatsResult::Ok);

    nats_->erase(kNameBucket, "readonly_erase_test");
}

TEST_F(DispatchRequestTest, GetStillWorksNormallyWhenWritesAreDisabled) {
    allow_writes_ = false;
    nats_->erase(kNameBucket, "readonly_get_test");
    ASSERT_TRUE(nats_->put(kNameBucket, "readonly_get_test", bytes("still-readable")).first);

    auto response_bytes = round_trip(encode_get(wire::KeyKind::Name, "readonly_get_test", 0));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r.remaining()), "still-readable");

    nats_->erase(kNameBucket, "readonly_get_test");
}

// --- Negative caching -------------------------------------------------------

TEST_F(DispatchRequestTest, NegativeCacheAvoidsSecondNatsRoundTripForNeverWrittenKey) {
    nats_->erase(kNameBucket, "never_written");

    // Drain that erase's own watch echo before proceeding: it's a direct
    // NATS call bypassing dispatch_request(), so its revision never reaches
    // revisions_, and the GET-miss below is about to populate a
    // negative-cache entry that -- for the same reason NATS gives no
    // revision for a key that's never existed -- also can't record one.
    // If the echo of *this* erase call instead arrived after that entry
    // existed, apply_pending_invalidations() would have nothing to compare
    // it against and would wrongly treat an echo of something that
    // logically happened *before* the GET below as new information,
    // evicting the entry this test is about to assert on. Give it a moment
    // to arrive and be processed first so nothing is left in flight to
    // race against.
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < drain_deadline) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // First GET is a genuine miss: local cache empty, NATS also confirms
    // absence -- must go through the deferred NATS path.
    auto response_bytes = round_trip(encode_get(wire::KeyKind::Name, "never_written", 0));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);

    // The miss is now negatively cached.
    auto it = name_cache_->find<NameTag>("never_written");
    ASSERT_NE(it, name_cache_->end<NameTag>());
    EXPECT_FALSE(it->found);

    // Second GET for the same key must resolve within a single pump --
    // proving it was answered from the negative-cache entry, not by
    // dispatching another NATS round trip (which would still be pending
    // after just one pump, like every other NATS-backed miss in this file).
    auto pending = send_request(encode_get(wire::KeyKind::Name, "never_written", 0));
    pump_server();
    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "a negative-cache hit must resolve synchronously, not dispatch to NATS";
    wire::Reader r2(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r2.u8()), wire::Status::NotFound);
    EXPECT_EQ(completions_.size(), 0u) << "a negative-cache hit must never touch the completion queue";
}

TEST_F(DispatchRequestTest, ErasedKeyIsNegativelyCachedSoNextGetAvoidsNats) {
    ASSERT_TRUE(nats_->put(kNameBucket, "erase_negcache_test", bytes("x")).first);

    auto erase_bytes = round_trip(encode_erase(wire::KeyKind::Name, "erase_negcache_test", 0));
    wire::Reader erase_r(erase_bytes.data(), erase_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(erase_r.u8()), wire::Status::Ok);

    // A GET right after the erase must resolve within a single pump --
    // proving it hit the negative-cache entry the erase itself just wrote,
    // not dispatching yet another NATS round trip to rediscover what this
    // same daemon just confirmed.
    auto pending = send_request(encode_get(wire::KeyKind::Name, "erase_negcache_test", 0));
    pump_server();
    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "should have resolved from the erase's own negative-cache entry";
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);
}

TEST_F(DispatchRequestTest, OwnEraseDoesNotSelfInvalidateItsNegativeCacheEntry) {
    ASSERT_TRUE(nats_->put(kNameBucket, "erase_self_test", bytes("x")).first);

    auto erase_bytes = round_trip(encode_erase(wire::KeyKind::Name, "erase_self_test", 0));
    wire::Reader erase_r(erase_bytes.data(), erase_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(erase_r.u8()), wire::Status::Ok);

    // Keep pumping for long enough that the watch echo of this exact delete
    // would have arrived and been applied if RevisionTracker didn't
    // recognize it as already-known -- the negative-cache entry must survive.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < deadline) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto it = name_cache_->find<NameTag>("erase_self_test");
    ASSERT_NE(it, name_cache_->end<NameTag>())
        << "own erase's negative-cache entry should not have been evicted by its own watch echo";
    EXPECT_FALSE(it->found);

    nats_->erase(kNameBucket, "erase_self_test");
}

// --- KeyOperationQueue: the fix for "the stale GET response race" ---------

TEST_F(DispatchRequestTest, ConcurrentGetMissAndPutOnSameKeySerializeCorrectly) {
    nats_->erase(kNameBucket, "race_key");
    ASSERT_TRUE(nats_->put(kNameBucket, "race_key", bytes("old-value")).first);

    // Dispatch the GET-miss first -- it fires its NATS fetch for the
    // pre-PUT value and nothing else, since "race_key" isn't cached yet.
    auto get_pending = send_request(encode_get(wire::KeyKind::Name, "race_key", 0));
    pump_server();
    EXPECT_FALSE(get_pending.receive().value().has_value()) << "GET should still be in flight";

    // Dispatch a PUT for the *same* key before the GET above has resolved.
    // Without KeyOperationQueue this would fire its own concurrent NATS
    // write; with it, it must sit queued behind the in-flight GET instead.
    auto put_pending = send_request(encode_put(wire::KeyKind::Name, "race_key", 0, bytes("new-value")));
    pump_server();
    EXPECT_FALSE(put_pending.receive().value().has_value()) << "PUT should be queued, not yet answered";

    // Confirm the PUT genuinely hasn't touched NATS yet.
    auto still_old = nats_->get(kNameBucket, "race_key");
    ASSERT_EQ(still_old.result, NatsResult::Ok);
    EXPECT_EQ(str(still_old.value), "old-value") << "PUT must not race ahead of the still-in-flight GET";

    // Let both complete, in the order they were dispatched.
    auto get_bytes = wait_for_response(get_pending);
    wire::Reader get_r(get_bytes.data(), get_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(get_r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(get_r.remaining()), "old-value")
        << "the GET legitimately ran before the PUT, so it must see the pre-PUT value";

    auto put_bytes = wait_for_response(put_pending);
    wire::Reader put_r(put_bytes.data(), put_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(put_r.u8()), wire::Status::Ok);

    // The cache and NATS must both now hold the PUT's value -- not a stale
    // overwrite from the earlier GET's completion (see README.md "the stale
    // GET response race" for the failure mode this used to allow).
    auto final_nats = nats_->get(kNameBucket, "race_key");
    ASSERT_EQ(final_nats.result, NatsResult::Ok);
    EXPECT_EQ(str(final_nats.value), "new-value");

    auto it = name_cache_->find<NameTag>("race_key");
    ASSERT_NE(it, name_cache_->end<NameTag>());
    EXPECT_EQ(str(it->record), "new-value") << "cache must reflect the PUT, not the earlier (now-superseded) GET";

    nats_->erase(kNameBucket, "race_key");
}

TEST_F(DispatchRequestTest, ConcurrentGetMissesOnSameKeyCoalesceInsteadOfDuplicateFetches) {
    nats_->erase(kNameBucket, "herd_key");
    ASSERT_TRUE(nats_->put(kNameBucket, "herd_key", bytes("herd-value")).first);

    auto pending1 = send_request(encode_get(wire::KeyKind::Name, "herd_key", 0));
    pump_server();  // dispatches GET 1, fires its NATS fetch
    auto pending2 = send_request(encode_get(wire::KeyKind::Name, "herd_key", 0));
    pump_server();  // dispatches GET 2 -- must queue behind GET 1, not fire its own fetch
    EXPECT_FALSE(pending1.receive().value().has_value());
    EXPECT_FALSE(pending2.receive().value().has_value());

    auto bytes1 = wait_for_response(pending1);
    wire::Reader r1(bytes1.data(), bytes1.size());
    ASSERT_EQ(static_cast<wire::Status>(r1.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r1.remaining()), "herd-value");

    // GET 2 must already be answered by the very same completion that
    // resolved GET 1 -- KeyOperationQueue::complete() runs GET 2's
    // now-queued closure inline, which finds the cache GET 1 just populated
    // and responds immediately, with no second NATS round trip in between.
    auto response2 = pending2.receive().value();
    ASSERT_TRUE(response2.has_value())
        << "GET 2 should have resolved as a local hit the instant GET 1's fetch completed";
    wire::Reader r2(response2->payload().data(), response2->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r2.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r2.remaining()), "herd-value");

    nats_->erase(kNameBucket, "herd_key");
}

// --- Backpressure: KeyOperationQueue's per-key depth limit -----------------

TEST_F(DispatchRequestTest, KeyQueueBackpressureRejectsRequestsBeyondPerKeyDepthLimit) {
    nats_->erase(kNameBucket, "backpressure_key");

    // Send more GETs for the SAME key than kKeyQueueDepth allows. The first
    // is dispatched to NATS; everything after it queues behind that one
    // in-flight operation -- until the queue is full, at which point
    // enqueue() must reject rather than keep growing it. Rejection itself
    // is synchronous (no network round trip involved), so it's always
    // resolved by the time this loop's own pump_server() call returns --
    // but *accepted* ones can resolve at any point after that (including
    // cascading through several at once the instant the one in-flight NATS
    // call completes, via KeyOperationQueue::complete()), so this test reads
    // final status per request via wait_for_response() below rather than
    // asserting anything about whether a given one is "still pending" at
    // any particular moment.
    std::vector<PendingResponseType> pendings;
    for (std::size_t i = 0; i < kKeyQueueDepth + 3; ++i) {
        pendings.push_back(send_request(encode_get(wire::KeyKind::Name, "backpressure_key", 0)));
        pump_server();
    }

    for (std::size_t i = 0; i < pendings.size(); ++i) {
        auto response_bytes = wait_for_response(pendings[i]);
        wire::Reader r(response_bytes.data(), response_bytes.size());
        const auto status = static_cast<wire::Status>(r.u8());
        if (i < kKeyQueueDepth) {
            EXPECT_NE(status, wire::Status::Error)
                << "request #" << i << " (within the depth limit) should not have been rejected";
        } else {
            EXPECT_EQ(status, wire::Status::Error)
                << "request #" << i << " (past the depth limit) should have been rejected";
        }
    }

    // A completely different key must be entirely unaffected by the first
    // key's queue being full -- backpressure is per-key, not global.
    auto other_bytes = round_trip(encode_get(wire::KeyKind::Id, "", 424242));
    wire::Reader other_r(other_bytes.data(), other_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(other_r.u8()), wire::Status::NotFound);

    nats_->erase(kNameBucket, "backpressure_key");
}

// --- Cross-daemon coherence: kv_watch-driven invalidation -----------------

TEST_F(DispatchRequestTest, ExternalWriteInvalidatesLocalCacheEntry) {
    nats_->erase(kNameBucket, "watch_external_test");

    // Read the key through once, exactly like a real client would, so it's
    // cached here the normal way (and revisions_ learns its revision from
    // that GET's completion, same as production).
    ASSERT_TRUE(nats_->put(kNameBucket, "watch_external_test", bytes("v1")).first);
    auto v1_bytes = round_trip(encode_get(wire::KeyKind::Name, "watch_external_test", 0));
    wire::Reader v1_r(v1_bytes.data(), v1_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(v1_r.u8()), wire::Status::Ok);
    ASSERT_NE(name_cache_->find<NameTag>("watch_external_test"), name_cache_->end<NameTag>());

    // Simulate a write from another process: goes straight to NATS, bypassing
    // dispatch_request()/KeyOperationQueue entirely, so revisions_ here has
    // no idea it happened until the watch event arrives.
    ASSERT_TRUE(nats_->put(kNameBucket, "watch_external_test", bytes("v2-from-elsewhere")).first);

    // Poll until the watch event lands and evicts the now-stale entry.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           name_cache_->find<NameTag>("watch_external_test") != name_cache_->end<NameTag>()) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(name_cache_->find<NameTag>("watch_external_test"), name_cache_->end<NameTag>())
        << "external write should have evicted the stale local entry via kv_watch";

    // And the next GET reads the fresh value through from NATS.
    auto v2_bytes = round_trip(encode_get(wire::KeyKind::Name, "watch_external_test", 0));
    wire::Reader v2_r(v2_bytes.data(), v2_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(v2_r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(v2_r.remaining()), "v2-from-elsewhere");

    nats_->erase(kNameBucket, "watch_external_test");
}

TEST_F(DispatchRequestTest, OwnWriteDoesNotSelfInvalidate) {
    nats_->erase(kIdBucket, "777");

    auto response_bytes = round_trip(encode_put(wire::KeyKind::Id, "", 777, bytes("self-write-value")));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    ASSERT_NE(id_cache_->find<IdTag>(777), id_cache_->end<IdTag>());

    // Keep pumping for long enough that the watch echo of this exact write
    // would have arrived and been applied if RevisionTracker didn't
    // recognize it as already-known -- the entry must survive.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < deadline) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto it = id_cache_->find<IdTag>(777);
    ASSERT_NE(it, id_cache_->end<IdTag>()) << "own write should not have been evicted by its own watch echo";
    EXPECT_EQ(str(it->record), "self-write-value");

    nats_->erase(kIdBucket, "777");
}

// --- Prewarm: kv_watch's initial burst populating the cache at startup -----
// (in these tests, prewarm_deadline_ set to a future time stands in for
// "still within the startup window" -- apply_pending_invalidations() can't
// tell a real initial-burst event apart from a live one arriving before its
// deadline closes, by design, so exercising it this way is faithful to the
// real code path.)

TEST_F(DispatchRequestTest, WithinPrewarmWindowExternalPutPopulatesCacheDirectly) {
    prewarm_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    nats_->erase(kNameBucket, "prewarm_put_test");
    ASSERT_TRUE(nats_->put(kNameBucket, "prewarm_put_test", bytes("prewarmed-value")).first);

    // No GET is ever sent for this key -- if it ends up in the cache, it can
    // only have gotten there via the prewarm path. Waits for the *specific*
    // expected end state, not just "any entry appeared": this key's name
    // could have a leftover tombstone in NATS from an earlier run of this
    // same test against the same long-lived nats-server, whose watch echo
    // could still be in flight and interleave with this test's own erase()/
    // put() above -- waiting for less than the exact final state risks
    // observing a stale intermediate one instead.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        pump_server();
        auto it = name_cache_->find<NameTag>("prewarm_put_test");
        if (it != name_cache_->end<NameTag>() && it->found && str(it->record) == "prewarmed-value") {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto it = name_cache_->find<NameTag>("prewarm_put_test");
    ASSERT_NE(it, name_cache_->end<NameTag>())
        << "the watch event for this put should have populated the cache directly during the prewarm window";
    EXPECT_TRUE(it->found);
    EXPECT_EQ(str(it->record), "prewarmed-value");

    nats_->erase(kNameBucket, "prewarm_put_test");
}

TEST_F(DispatchRequestTest, WithinPrewarmWindowExternalDeleteNegativelyPopulatesCache) {
    // Put first and let its own (non-prewarm, since prewarm_deadline_ is
    // still in the past here) watch echo fully drain, so the only event the
    // prewarm window below observes is the delete -- otherwise the put's
    // own echo could land inside the polling loop too and satisfy "an entry
    // exists" before the delete's negative one does.
    ASSERT_TRUE(nats_->put(kNameBucket, "prewarm_del_test", bytes("x")).first);
    for (int i = 0; i < 20; ++i) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    prewarm_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    ASSERT_TRUE(nats_->erase(kNameBucket, "prewarm_del_test").first);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        pump_server();
        auto it = name_cache_->find<NameTag>("prewarm_del_test");
        if (it != name_cache_->end<NameTag>() && !it->found) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto it = name_cache_->find<NameTag>("prewarm_del_test");
    ASSERT_NE(it, name_cache_->end<NameTag>())
        << "the watch event for this delete should have negatively populated the cache during the prewarm window";
    EXPECT_FALSE(it->found);

    // And a GET for it must resolve as a local negative hit -- no NATS round trip.
    auto pending = send_request(encode_get(wire::KeyKind::Name, "prewarm_del_test", 0));
    pump_server();
    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "should have resolved from the prewarmed negative-cache entry";
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);
}

TEST_F(DispatchRequestTest, AfterPrewarmWindowExternalWriteStillOnlyEvicts) {
    // A short-lived window that will definitely have closed by the time the
    // event below is processed -- confirms prewarming really is scoped to
    // the window, not left on permanently.
    prewarm_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    nats_->erase(kNameBucket, "post_prewarm_test");
    name_cache_->emplace(NameEntry{"post_prewarm_test", bytes("stale-local-value")});
    ASSERT_TRUE(nats_->put(kNameBucket, "post_prewarm_test", bytes("new-external-value")).first);

    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // let the prewarm window close

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           name_cache_->find<NameTag>("post_prewarm_test") != name_cache_->end<NameTag>()) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    EXPECT_EQ(name_cache_->find<NameTag>("post_prewarm_test"), name_cache_->end<NameTag>())
        << "outside the prewarm window, an external write should still just evict, not populate directly";

    nats_->erase(kNameBucket, "post_prewarm_test");
}

// --- GetAll(prefix): a primary key that's really several NATS keys --------

TEST_F(DispatchRequestTest, GetAllPrefixFetchesAllMatchingKeysFromNats) {
    nats_->erase(kNameBucket, "getall_prefix_test.a");
    nats_->erase(kNameBucket, "getall_prefix_test.b");
    nats_->erase(kNameBucket, "getall_prefix_test_unrelated");  // no "." after the prefix -- must not match
    ASSERT_TRUE(nats_->put(kNameBucket, "getall_prefix_test.a", bytes("value-a")).first);
    ASSERT_TRUE(nats_->put(kNameBucket, "getall_prefix_test.b", bytes("value-b")).first);
    ASSERT_TRUE(nats_->put(kNameBucket, "getall_prefix_test_unrelated", bytes("should-not-appear")).first);

    auto response_bytes = round_trip(encode_get_all_by_prefix("getall_prefix_test"));
    auto [entries, truncated] = decode_found_all_with_keys(response_bytes);
    EXPECT_FALSE(truncated);
    ASSERT_EQ(entries.size(), 2u);
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    EXPECT_EQ(entries[0].key, "getall_prefix_test.a");
    EXPECT_EQ(entries[0].value, "value-a");
    EXPECT_EQ(entries[1].key, "getall_prefix_test.b");
    EXPECT_EQ(entries[1].value, "value-b");

    // Each match is now individually addressable as its own NameCache entry.
    auto it_a = name_cache_->find<NameTag>("getall_prefix_test.a");
    ASSERT_NE(it_a, name_cache_->end<NameTag>());
    EXPECT_EQ(str(it_a->record), "value-a");
    auto it_b = name_cache_->find<NameTag>("getall_prefix_test.b");
    ASSERT_NE(it_b, name_cache_->end<NameTag>());
    EXPECT_EQ(str(it_b->record), "value-b");

    // And the unrelated key must not have been swept in.
    auto it_unrelated = name_cache_->find<NameTag>("getall_prefix_test_unrelated");
    EXPECT_TRUE(it_unrelated == name_cache_->end<NameTag>() || str(it_unrelated->record) != "should-not-appear");

    nats_->erase(kNameBucket, "getall_prefix_test.a");
    nats_->erase(kNameBucket, "getall_prefix_test.b");
    nats_->erase(kNameBucket, "getall_prefix_test_unrelated");
}

TEST_F(DispatchRequestTest, GetAllPrefixReturnsNotFoundWhenNoKeysMatch) {
    auto response_bytes = round_trip(encode_get_all_by_prefix("no_such_prefix_anywhere"));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);
}

TEST_F(DispatchRequestTest, GetAllPrefixTruncatesAtMaxResults) {
    max_getall_results_ = 2;
    for (const char* suffix : {"a", "b", "c"}) {
        auto key = std::string("getall_truncate_test.") + suffix;
        nats_->erase(kNameBucket, key);
        ASSERT_TRUE(nats_->put(kNameBucket, key, bytes("v")).first);
    }

    auto response_bytes = round_trip(encode_get_all_by_prefix("getall_truncate_test"));
    auto [entries, truncated] = decode_found_all_with_keys(response_bytes);
    EXPECT_TRUE(truncated);
    EXPECT_EQ(entries.size(), 2u) << "must fetch no more than max_getall_results, even though 3 keys matched";

    for (const char* suffix : {"a", "b", "c"}) {
        nats_->erase(kNameBucket, std::string("getall_truncate_test.") + suffix);
    }
}

TEST_F(DispatchRequestTest, GetAllWithCategoryKindIsRejectedNatsHasNoCategoryEquivalent) {
    // GetAll(KeyKind::Category) is the *other* GetAll flavor -- local-cache
    // only (server.cpp), no NATS equivalent -- see cache_service.hpp
    // "Non-unique key lookup (GetAll)". server_readthrough.cpp must reject
    // it outright rather than silently misinterpreting the category string
    // as a prefix.
    auto pending = send_request(encode_get_all("some_category"));
    pump_server();  // rejection is synchronous -- no NATS round trip involved
    auto response = pending.receive().value();
    ASSERT_TRUE(response.has_value()) << "a rejected GetAll(category) must resolve immediately";
    wire::Reader r(response->payload().data(), response->payload().number_of_bytes());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Error);
    EXPECT_EQ(completions_.size(), 0u);
}

// --- Security-keyed cache (5-field composite key) ---------------------------

TEST_F(DispatchRequestTest, SecurityLocalMissReadsThroughToNatsAndPopulatesCache) {
    const auto nats_key = SecurityKey::key("EQUITY", "037833100", "US0378331005", "2046251", "AAPL_OQ");
    nats_->erase(kSecurityBucket, nats_key);
    ASSERT_TRUE(nats_->put(kSecurityBucket, nats_key, bytes("Apple Inc.")).first);

    auto response_bytes =
        round_trip(encode_get_security("EQUITY", "037833100", "US0378331005", "2046251", "AAPL_OQ"));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(r.remaining()), "Apple Inc.");

    auto it = security_cache_->find<SecurityKeyTag>(
        boost::make_tuple(std::string("EQUITY"), std::string("037833100"), std::string("US0378331005"),
                           std::string("2046251"), std::string("AAPL_OQ")));
    ASSERT_NE(it, security_cache_->end<SecurityKeyTag>());
    EXPECT_EQ(str(it->record), "Apple Inc.");

    nats_->erase(kSecurityBucket, nats_key);
}

TEST_F(DispatchRequestTest, SecurityPutIsWriteThroughAndAppliesOnCompletion) {
    const auto nats_key = SecurityKey::key("EQUITY", "023135106", "US0231351067", "2044231", "AMZN_OQ");
    nats_->erase(kSecurityBucket, nats_key);

    auto response_bytes = round_trip(
        encode_put_security("EQUITY", "023135106", "US0231351067", "2044231", "AMZN_OQ", bytes("Amazon.com Inc.")));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);

    auto nats_result = nats_->get(kSecurityBucket, nats_key);
    ASSERT_EQ(nats_result.result, NatsResult::Ok);
    EXPECT_EQ(str(nats_result.value), "Amazon.com Inc.");

    auto it = security_cache_->find<SecurityKeyTag>(
        boost::make_tuple(std::string("EQUITY"), std::string("023135106"), std::string("US0231351067"),
                           std::string("2044231"), std::string("AMZN_OQ")));
    ASSERT_NE(it, security_cache_->end<SecurityKeyTag>());
    EXPECT_EQ(str(it->record), "Amazon.com Inc.");

    nats_->erase(kSecurityBucket, nats_key);
}

TEST_F(DispatchRequestTest, SecurityEraseIsWriteThroughAndAppliesOnCompletion) {
    const auto nats_key = SecurityKey::key("EQUITY", "88160R101", "US88160R1014", "2542291", "TSLA_OQ");
    ASSERT_TRUE(nats_->put(kSecurityBucket, nats_key, bytes("Tesla Inc.")).first);

    auto response_bytes =
        round_trip(encode_erase_security("EQUITY", "88160R101", "US88160R1014", "2542291", "TSLA_OQ"));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::Ok);

    EXPECT_EQ(nats_->get(kSecurityBucket, nats_key).result, NatsResult::NotFound);

    // Negatively cached, same as Name/Id's Erase -- see NegativeCache tests
    // above.
    auto it = security_cache_->find<SecurityKeyTag>(
        boost::make_tuple(std::string("EQUITY"), std::string("88160R101"), std::string("US88160R1014"),
                           std::string("2542291"), std::string("TSLA_OQ")));
    ASSERT_NE(it, security_cache_->end<SecurityKeyTag>());
    EXPECT_FALSE(it->found);
}

// --- Security-keyed cache: pattern find (the reason pattern() exists) ------

TEST_F(DispatchRequestTest, FindSecurityMatchesInteriorWildcardEvenThoughIsinIsNotALeadingField) {
    // Same scenario as test/security_key_nats_test.cpp's
    // PatternFindsByAssetTypeAndIsinEvenThoughIsinIsNotALeadingField, but
    // driven through dispatch_request() end to end rather than NatsBridge
    // directly.
    const auto apple = SecurityKey::key("EQUITY", "037833100", "US0378331005", "2046251", "AAPL_OQ2");
    const auto msft = SecurityKey::key("EQUITY", "594918104", "US5949181045", "2588173", "MSFT_OQ2");
    const auto bond_same_isin = SecurityKey::key("BOND", "000000000", "US0378331005", "0000000", "N_A2");
    nats_->erase(kSecurityBucket, apple);
    nats_->erase(kSecurityBucket, msft);
    nats_->erase(kSecurityBucket, bond_same_isin);
    ASSERT_TRUE(nats_->put(kSecurityBucket, apple, bytes("Apple Inc.")).first);
    ASSERT_TRUE(nats_->put(kSecurityBucket, msft, bytes("Microsoft Corp.")).first);
    ASSERT_TRUE(nats_->put(kSecurityBucket, bond_same_isin, bytes("some bond, same ISIN token")).first);

    // ASSET_TYPE+ISIN known; CUSIP/SEDOL/RIC wildcarded -- ISIN sits between
    // two wildcarded positions, which only pattern() (not prefix_pattern())
    // can express.
    auto response_bytes = round_trip(
        encode_find_security("EQUITY", std::nullopt, std::string("US0378331005"), std::nullopt, std::nullopt));
    auto [entries, truncated] = decode_found_all_with_keys(response_bytes);
    EXPECT_FALSE(truncated);
    ASSERT_EQ(entries.size(), 1u) << "must match Apple's EQUITY row, not MSFT's and not the BOND row that "
                                      "reuses the same ISIN under a different ASSET_TYPE";
    EXPECT_EQ(entries[0].key, apple);
    EXPECT_EQ(entries[0].value, "Apple Inc.");

    // Individually addressable as its own SecurityCache entry now.
    auto it = security_cache_->find<SecurityKeyTag>(
        boost::make_tuple(std::string("EQUITY"), std::string("037833100"), std::string("US0378331005"),
                           std::string("2046251"), std::string("AAPL_OQ2")));
    ASSERT_NE(it, security_cache_->end<SecurityKeyTag>());
    EXPECT_EQ(str(it->record), "Apple Inc.");

    nats_->erase(kSecurityBucket, apple);
    nats_->erase(kSecurityBucket, msft);
    nats_->erase(kSecurityBucket, bond_same_isin);
}

TEST_F(DispatchRequestTest, FindSecurityReturnsNotFoundWhenNoKeysMatch) {
    auto response_bytes = round_trip(encode_find_security(std::string("NO_SUCH_ASSET_TYPE"), std::nullopt,
                                                             std::nullopt, std::nullopt, std::nullopt));
    wire::Reader r(response_bytes.data(), response_bytes.size());
    EXPECT_EQ(static_cast<wire::Status>(r.u8()), wire::Status::NotFound);
}

// --- Cross-daemon coherence: kv_watch-driven invalidation, security bucket -

TEST_F(DispatchRequestTest, SecurityExternalWriteInvalidatesLocalCacheEntry) {
    const auto nats_key = SecurityKey::key("EQUITY", "594918104", "US5949181045", "2588173", "MSFT_OQ3");
    nats_->erase(kSecurityBucket, nats_key);

    ASSERT_TRUE(nats_->put(kSecurityBucket, nats_key, bytes("v1")).first);
    auto v1_bytes = round_trip(encode_get_security("EQUITY", "594918104", "US5949181045", "2588173", "MSFT_OQ3"));
    wire::Reader v1_r(v1_bytes.data(), v1_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(v1_r.u8()), wire::Status::Ok);

    // Simulate a write from another process, bypassing dispatch_request()
    // entirely -- same idea as ExternalWriteInvalidatesLocalCacheEntry above.
    ASSERT_TRUE(nats_->put(kSecurityBucket, nats_key, bytes("v2-from-elsewhere")).first);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto still_cached = [&] {
        return security_cache_->find<SecurityKeyTag>(
                   boost::make_tuple(std::string("EQUITY"), std::string("594918104"), std::string("US5949181045"),
                                      std::string("2588173"), std::string("MSFT_OQ3"))) !=
               security_cache_->end<SecurityKeyTag>();
    };
    while (std::chrono::steady_clock::now() < deadline && still_cached()) {
        pump_server();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(still_cached()) << "external write should have evicted the stale local entry via kv_watch";

    auto v2_bytes = round_trip(encode_get_security("EQUITY", "594918104", "US5949181045", "2588173", "MSFT_OQ3"));
    wire::Reader v2_r(v2_bytes.data(), v2_bytes.size());
    ASSERT_EQ(static_cast<wire::Status>(v2_r.u8()), wire::Status::Ok);
    EXPECT_EQ(str(v2_r.remaining()), "v2-from-elsewhere");

    nats_->erase(kSecurityBucket, nats_key);
}

TEST_F(DispatchRequestTest, UnknownOpIsRejectedInsteadOfErasing) {
    ASSERT_TRUE(nats_->put(kIdBucket, "4242", bytes("keep-me")).first);
    auto request = encode_erase(wire::KeyKind::Id, "", 4242);
    request[0] = 0x7f;

    const auto response = round_trip(request);
    EXPECT_EQ(static_cast<wire::Status>(response[0]), wire::Status::Error);
    EXPECT_EQ(nats_->get(kIdBucket, "4242").result, NatsResult::Ok);
    nats_->erase(kIdBucket, "4242");
}

// A GET whose NATS read finished before an external write, but whose
// completion is only processed after that write's watch event was already
// applied, must not leave the old value cached.
TEST_F(DispatchRequestTest, CompletionOlderThanAnAppliedInvalidationIsNotLeftInTheCache) {
    nats_->erase(kNameBucket, "stale_test");
    ASSERT_TRUE(nats_->put(kNameBucket, "stale_test", bytes("old")).first);

    auto pending = send_request(encode_get(wire::KeyKind::Name, "stale_test", 0));
    while (key_queue_.size() == 0) {  // until the request is received and dispatched
        pump_server();
    }
    while (completions_.size() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    revisions_.observe(name_queue_key("stale_test"), std::uint64_t{1} << 60);  // the newer write's event

    const auto response = wait_for_response(pending);
    EXPECT_EQ(static_cast<wire::Status>(response[0]), wire::Status::Ok);  // current when NATS answered
    EXPECT_FALSE(name_cache_->contains_no_update<NameTag>(std::string("stale_test")));
    nats_->erase(kNameBucket, "stale_test");
}

TEST_F(DispatchRequestTest, NonNumericKeyInIdBucketIsIgnored) {
    for (const char* key : {"not-a-number", "12abc", "007", "99999999999999999999"}) {
        invalidations_.push(CacheKind::Id, key, std::uint64_t{1} << 60, bytes("x"), true);
    }
    prewarm_deadline_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    EXPECT_NO_THROW(pump_server());
    EXPECT_FALSE(id_cache_->contains_no_update<IdTag>(std::int64_t{12}));
    EXPECT_FALSE(id_cache_->contains_no_update<IdTag>(std::int64_t{7}));
}

TEST_F(DispatchRequestTest, ClientThatGaveUpBeforeTheResponseDoesNotBreakTheServer) {
    nats_->erase(kNameBucket, "abandoned");
    {
        auto abandoned = send_request(encode_get(wire::KeyKind::Name, "abandoned", 0));
        pump_server();
    }  // PendingResponse dropped while the NATS read is in flight
    const auto response = round_trip(encode_get(wire::KeyKind::Name, "abandoned", 0));
    EXPECT_EQ(static_cast<wire::Status>(response[0]), wire::Status::NotFound);
}

TEST(RevisionTrackerTest, IsBoundedAndTracksStaleness) {
    RevisionTracker tracker(100);
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(tracker.observe("N:" + std::to_string(i), 5));
    }
    EXPECT_EQ(tracker.size(), 100u);
    EXPECT_FALSE(tracker.observe("N:999", 5));
    EXPECT_TRUE(tracker.is_stale("N:999", 4));
    EXPECT_FALSE(tracker.is_stale("N:999", 5));
    EXPECT_FALSE(tracker.is_stale("N:never-seen", 1));
}

}  // namespace
}  // namespace poc
