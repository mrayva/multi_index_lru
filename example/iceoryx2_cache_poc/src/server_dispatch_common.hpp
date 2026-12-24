/// Machinery shared by both the read path (server_dispatch_read.hpp) and
/// the write path (server_dispatch_write.hpp): the request-handle type,
/// the deferred-completion queue NATS results flow back through,
/// per-key operation serialization, and cross-daemon coherence (kv_watch
/// invalidation). Nothing in this file is read-only or write-only --
/// CompletionQueue and KeyOperationQueue in particular are shared *because*
/// a Get and a Put on the same key must still serialize against each other,
/// even though the two operations now live in separate files.
///
/// `ActiveRequestType`/`ActiveRequestPtr`/`respond()` -- the only
/// transport-specific names this file (or dispatch_read/write.hpp) ever
/// touches -- come from whichever of active_request_iceoryx2.hpp /
/// active_request_ecal.hpp / active_request_zenoh.hpp is selected below, by
/// whether POC_USE_ECAL / POC_USE_ZENOH is defined (see CMakeLists.txt:
/// cache_poc_server_readthrough_ecal / cache_poc_server_readthrough_zenoh
/// define one or the other, cache_poc_server_readthrough defines neither).
/// Everything else in this file, and all of dispatch_request()/
/// dispatch_read_request()/dispatch_write_request(), is identical
/// regardless of which is selected.
///
/// See server_readthrough.cpp's file comment and README.md's "the
/// concurrency model" for the design this implements, including
/// KeyOperationQueue below, which serializes operations on the same key so
/// a GET can never race a concurrent PUT/ERASE for that key and return an
/// inconsistent result.
#pragma once

#include "cache_service.hpp"

#if defined(POC_USE_ECAL)
#include "active_request_ecal.hpp"
#elif defined(POC_USE_ZENOH)
#include "active_request_zenoh.hpp"
#else
#include "active_request_iceoryx2.hpp"
#endif

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace poc {

// Defaults only -- dispatch_request() takes the actual bucket names as
// parameters so server_readthrough.cpp can override them via
// --name-bucket/--id-bucket/--security-bucket or
// MIL_NAME_BUCKET/MIL_ID_BUCKET/MIL_SECURITY_BUCKET (see config.hpp). Kept
// as named constants since tests and client_readthrough.cpp still want a
// sensible fixed default to talk to.
inline constexpr auto kNameBucket = "mil_by_name";
inline constexpr auto kIdBucket = "mil_by_id";
inline constexpr auto kSecurityBucket = "mil_by_security";

// Runs on the main thread once a deferred request's NATS operation has
// completed: applies whatever cache mutation is needed (a Get populating the
// cache on a NATS hit, or a Put/Erase applying now that NATS confirmed it)
// and returns the response bytes to send.
using ApplyFn = std::function<std::vector<std::uint8_t>(NameCache&, IdCache&, SecurityCache&)>;

struct PendingCompletion {
    ActiveRequestPtr active_request;
    ApplyFn apply;
    std::string description;  // for logging only, e.g. "GET name=\"alice\"" -- built on whichever
                               // thread calls push(), but only ever printed on the main thread's
                               // drain loop, so it doesn't need to touch std::cout itself.
    std::string queue_key;     // KeyOperationQueue key this completion must release when applied.
    std::uint64_t revision = 0;  // valid iff has_revision -- see RevisionTracker
    bool has_revision = false;   // true for a successful GET-populate, PUT, or Erase; false for a
                                  // failed op, or a GET-populate that found nothing (a key that's
                                  // never existed has no revision to record)
    // GetAll only: {KeyOperationQueue-style key, revision} of every record
    // `apply` caches, so each gets the same staleness check a Get does.
    std::vector<std::pair<std::string, std::uint64_t>> entry_revisions;
};

// Shared between the main iceoryx2 thread and NatsBridge's background NATS
// I/O thread. NATS completions are pushed here (cheaply -- no cache access,
// no iceoryx2 API calls) from the NATS thread; only the main thread ever
// drains it, which is where the actual cache mutation and iceoryx2 response
// happen. That keeps both multi_index_lru::Container's single-owner/
// no-locking contract and iceoryx2's Server/ActiveRequest usage confined to
// one thread. Read and write completions share one queue and are drained
// together, in arrival order -- there's no reason for the main loop to treat
// them differently once NATS has already answered.
class CompletionQueue {
public:
    void push(ActiveRequestPtr active_request, ApplyFn apply, std::string description, std::string queue_key,
              std::uint64_t revision = 0, bool has_revision = false,
              std::vector<std::pair<std::string, std::uint64_t>> entry_revisions = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.push_back(PendingCompletion{std::move(active_request), std::move(apply), std::move(description),
                                            std::move(queue_key), revision, has_revision,
                                            std::move(entry_revisions)});
    }

    std::vector<PendingCompletion> drain() {
        std::vector<PendingCompletion> out;
        std::lock_guard<std::mutex> lock(mutex_);
        out.swap(items_);
        return out;
    }

    // Test-only: how many completions are currently queued, without draining
    // them. Not used by server_readthrough.cpp's main loop.
    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<PendingCompletion> items_;
};

// Serializes operations on the same (cache, key) so at most one is ever "in
// flight" at a time -- without this, a GET-miss racing a concurrent PUT for
// the same key can return a stale value to the GET caller even though the
// cache itself converges correctly (the stale value's cache write is a safe
// no-op against the now-present key, but the *response* bytes were already
// built from the stale fetch before the race was noticed). See README.md
// "the stale GET response race" for the full scenario this closes. This is
// exactly why KeyOperationQueue lives here rather than in the read- or
// write-specific file: a Get and a Put on the same key must serialize
// against *each other*, so both dispatch_read_request() and
// dispatch_write_request() need the same instance.
//
// A side effect: concurrent GET-misses on the same never-cached key now also
// naturally coalesce -- the second GET queues behind the first instead of
// firing its own redundant NATS round trip, and finds a local hit once the
// first GET's completion has populated the cache. That's the thundering-herd
// protection the old blocking-bridge design gave for free and the move to
// non-blocking dispatch had otherwise dropped.
//
// Backpressure: `max_depth_per_key` caps how many operations (in flight plus
// queued) a single key can accumulate. Without a cap, a client (or several)
// hammering one hot key with PUTs -- each necessarily serialized behind the
// last since they share a key -- can queue arbitrarily many closures (each
// holding an ActiveRequestPtr and its own captured request bytes) with
// throughput bounded by NATS round-trip latency alone; README.md "Load
// testing" measured this directly (memory tracked queue depth and receded
// once it drained, so not a leak, but nothing was stopping that depth from
// growing without limit). Once a key is at capacity, enqueue() rejects
// instead of queuing -- the caller responds Error immediately, rather than
// making the caller wait behind an ever-growing backlog for a key that's
// clearly not keeping up. Other keys are entirely unaffected: this is a
// per-key limit, not a global one.
//
// enqueue() and complete() are only ever called from the main iceoryx2
// thread (dispatch_read_request()/dispatch_write_request()'s call sites and
// CompletionQueue's drain loop in server_readthrough.cpp's main()), never
// from the NATS thread, so no locking is needed here.
class KeyOperationQueue {
public:
    explicit KeyOperationQueue(std::size_t max_depth_per_key) : max_depth_per_key_(max_depth_per_key) {
        if (max_depth_per_key == 0) {
            throw std::invalid_argument("KeyOperationQueue: max_depth_per_key must be positive");
        }
    }

    // If no operation is currently in flight for `key`, runs `op` immediately
    // (synchronously, before returning) and returns true. If one already is,
    // queues `op` to run automatically once the current holder calls
    // complete(key) and returns true -- unless `key`'s queue (in flight plus
    // already queued) is already at max_depth_per_key, in which case `op` is
    // left untouched and this returns false: the caller must respond to
    // that request itself instead (see dispatch_read_request()'s/
    // dispatch_write_request()'s rejection paths).
    bool enqueue(const std::string& key, std::function<void()> op) {
        auto it = queues_.find(key);
        if (it != queues_.end() && it->second.size() >= max_depth_per_key_) {
            return false;
        }
        auto& q = queues_[key];
        q.push_back(std::move(op));
        if (q.size() == 1) {
            // Run from a copy, not a reference into the deque: op's own body
            // may call complete(key) synchronously (the local-hit path
            // does), which would pop/erase this very deque entry while it's
            // still executing if we invoked it in place.
            std::function<void()> to_run = q.front();
            to_run();
        }
        return true;
    }

    // Must be called exactly once, when the operation currently at the front
    // of `key`'s queue has fully finished (cache mutated if needed, response
    // sent). Starts the next queued operation for `key`, if any.
    void complete(const std::string& key) {
        auto it = queues_.find(key);
        if (it == queues_.end()) {
            return;
        }
        it->second.pop_front();
        if (it->second.empty()) {
            queues_.erase(it);
            return;
        }
        std::function<void()> to_run = it->second.front();
        to_run();
    }

    // Test-only: how many keys currently have an operation in flight.
    std::size_t size() const { return queues_.size(); }

private:
    std::size_t max_depth_per_key_;
    std::unordered_map<std::string, std::deque<std::function<void()>>> queues_;
};

inline std::string name_queue_key(const std::string& name) { return "N:" + name; }
inline std::string id_queue_key(std::int64_t id) { return "I:" + std::to_string(id); }
// SecurityKey::key() both validates the 5 fields and joins them -- reusing
// it here (rather than hand-joining) means this queue key can never drift
// from the actual NATS key the same request derives in server_dispatch_read
// .hpp/server_dispatch_write.hpp.
inline std::string security_queue_key(const std::string& asset_type, const std::string& cusip,
                                       const std::string& isin, const std::string& sedol, const std::string& ric) {
    return "S:" + SecurityKey::key(asset_type, cusip, isin, sedol, ric);
}

// Splits a SecurityKey composite NATS key ("asset_type.cusip.isin.sedol.ric")
// back into its 5 fields -- safe because validate_nats_key_field() (nats_key
// .hpp) already rejects '.' inside any field value, so a key built by
// SecurityKey::key() has exactly 4 dots, unambiguously. Used by
// apply_pending_invalidations() below: a kv_watch event only carries the
// full NATS key, not the individual fields that produced it.
inline std::array<std::string, 5> split_security_key(const std::string& composite_key) {
    std::array<std::string, 5> fields;
    std::size_t start = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        const auto dot = (i < 4) ? composite_key.find('.', start) : std::string::npos;
        fields[i] = composite_key.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        start = (dot == std::string::npos) ? composite_key.size() : dot + 1;
    }
    return fields;
}

// Cross-daemon coherence, part 1: tracks the highest NATS KV revision this
// daemon already knows about for each key. Used two ways:
//   - After applying a value from our own GET-populate or PUT completion,
//     observe() records that revision.
//   - When a kv_watch event arrives (InvalidationQueue below), observe()
//     reports whether that revision is genuinely new information. If it
//     isn't -- because it's an echo of a write this same daemon just made,
//     arriving back through its own watch subscription -- the caller skips
//     invalidating, avoiding the pointless evict-then-immediately-refetch
//     "flicker" a daemon would otherwise inflict on every one of its own
//     writes.
//
// Bounded: a long-running daemon sees every key ever written to its buckets,
// so remembering all of them forever would leak. The least recently observed
// keys are forgotten first. Forgetting one costs at most a redundant
// eviction if an echo for it is still in flight.
//
// Only ever touched from the main iceoryx2 thread (the read/write dispatch
// functions' apply closures and process_nats_events() below), so no locking
// is needed here.
class RevisionTracker {
public:
    static constexpr std::size_t kDefaultCapacity = 65536;

    explicit RevisionTracker(std::size_t capacity = kDefaultCapacity) : known_(capacity) {}

    // Returns true if `revision` is new information -- greater than whatever
    // was already recorded for `key` (or nothing was recorded yet) -- and
    // if so updates the record (so a later duplicate report of the same
    // revision, from any source, is recognized as already-known).
    bool observe(const std::string& key, std::uint64_t revision) {
        auto [it, inserted] = known_.emplace_with_iterator(Entry{key, revision});
        if (inserted) {
            return true;
        }
        if (revision > it->revision) {
            it->revision = revision;
            return true;
        }
        return false;
    }

    // True if a revision newer than `revision` has been recorded for `key`,
    // i.e. a value read or written at `revision` is already out of date.
    bool is_stale(const std::string& key, std::uint64_t revision) const {
        const auto it = known_.find_no_update<KeyTag>(key);
        return it != known_.end<KeyTag>() && it->revision > revision;
    }

    std::size_t size() const { return known_.size(); }

private:
    struct KeyTag {};
    struct Entry {
        std::string key;
        mutable std::uint64_t revision;  // not part of any index
    };

    multi_index_lru::Container<
        Entry, boost::multi_index::indexed_by<boost::multi_index::hashed_unique<
                   boost::multi_index::tag<KeyTag>, boost::multi_index::member<Entry, std::string, &Entry::key>>>>
        known_;
};

// Cross-daemon coherence, part 2: a NATS kv_watch change event, in the form
// the main thread needs to act on it (see apply_pending_invalidations()
// below). Built on the NATS thread (inside NatsBridge::watch()'s callback,
// wired up in server_readthrough.cpp's main()); only ever applied on the
// main thread.
//
// `value`/`is_put` carry the watch event's own payload -- during the
// startup prewarm window (see apply_pending_invalidations()) that's used to
// populate the cache directly instead of merely evicting, since kv_watch's
// initial burst (NATS delivering the *current* value of every existing key
// immediately on subscribe) already hands over the data; no reason to throw
// it away and pay a separate kv_get for it. Outside the prewarm window
// they're unused -- ordinary invalidation still just evicts, unchanged.
enum class CacheKind { Name, Id, Security };

struct PendingInvalidation {
    CacheKind cache_kind;
    // NameCache key verbatim, IdCache key as its decimal string form, or
    // SecurityCache's full composite NATS key ("asset_type.cusip.isin.sedol
    // .ric" -- split back into fields via split_security_key() above).
    std::string key;
    std::uint64_t revision;
    std::vector<std::uint8_t> value;  // valid iff is_put
    bool is_put;                      // true for a put, false for a del/purge
};

// Thread-safe hand-off for PendingInvalidation, same shape as CompletionQueue.
class InvalidationQueue {
public:
    void push(CacheKind cache_kind, std::string key, std::uint64_t revision, std::vector<std::uint8_t> value,
              bool is_put) {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.push_back(
            PendingInvalidation{cache_kind, std::move(key), revision, std::move(value), is_put});
    }

    std::vector<PendingInvalidation> drain() {
        std::vector<PendingInvalidation> out;
        std::lock_guard<std::mutex> lock(mutex_);
        out.swap(items_);
        return out;
    }

private:
    std::mutex mutex_;
    std::vector<PendingInvalidation> items_;
};

// IdCache keys are stored in NATS as decimal strings. Anything can write to
// the bucket, though, so a key that isn't the canonical form of an int64 is
// possible -- and can't correspond to any IdCache entry.
inline std::optional<std::int64_t> parse_id_key(const std::string& key) {
    std::int64_t id = 0;
    const auto [end, error] = std::from_chars(key.data(), key.data() + key.size(), id);
    if (error != std::errc{} || end != key.data() + key.size() || std::to_string(id) != key) {
        return std::nullopt;
    }
    return id;
}

// Drops whatever the caches hold for a KeyOperationQueue-style key ("N:" /
// "I:" / "S:" + NATS key). Returns true if something was dropped.
inline bool evict_by_queue_key(NameCache& name_cache, IdCache& id_cache, SecurityCache& security_cache,
                               const std::string& queue_key) {
    const auto key = queue_key.substr(2);
    switch (queue_key[0]) {
        case 'N': return name_cache.erase<NameTag>(key);
        case 'I': {
            const auto id = parse_id_key(key);
            return id && id_cache.erase<IdTag>(*id);
        }
        case 'S': {
            const auto f = split_security_key(key);
            return security_cache.erase<SecurityKeyTag>(boost::make_tuple(f[0], f[1], f[2], f[3], f[4]));
        }
        default: return false;
    }
}

// Applies every invalidation in `pending`: for each one that's genuinely
// new information (per `revisions`, not an echo of this daemon's own recent
// write), either prewarms or invalidates the corresponding local entry --
// see `prewarm_deadline` below. Called by process_nats_events() below. Neither read- nor write-specific: an invalidation can
// originate from another daemon's write, a raw `nats kv put`, or (before
// RevisionTracker suppresses the echo) this daemon's own write.
//
// `prewarm_deadline`: while `steady_clock::now()` is still before it (see
// --prewarm-window-ms/MIL_PREWARM_WINDOW_MS, computed once in
// server_readthrough.cpp's main() right after the watch subscriptions are
// established), every event -- burst or, if any slip in before the window
// closes, genuinely live -- populates the cache directly from the event's
// own value (or, for a del/purge, negative-caches the absence) instead of
// evicting. This is deliberately scoped to *startup only*: once the
// deadline passes, behavior reverts to plain eviction exactly as before,
// unchanged -- ongoing operation doesn't turn kv_watch into a general
// refresh mechanism, only the cold-start burst benefits from it. A
// deadline already in the past (the default in tests that don't care about
// prewarming) means this is a no-op and every event is handled the old way.
inline void apply_pending_invalidations(NameCache& name_cache, IdCache& id_cache, SecurityCache& security_cache,
                                         RevisionTracker& revisions, std::vector<PendingInvalidation> pending,
                                         std::chrono::steady_clock::time_point prewarm_deadline) {
    const bool prewarming = std::chrono::steady_clock::now() < prewarm_deadline;
    for (auto& invalidation : pending) {
        std::string qkey;
        std::int64_t id = 0;
        switch (invalidation.cache_kind) {
            case CacheKind::Name: qkey = name_queue_key(invalidation.key); break;
            case CacheKind::Id: {
                const auto parsed = parse_id_key(invalidation.key);
                if (!parsed) {
                    continue;  // not a key this daemon could ever have cached
                }
                id = *parsed;
                qkey = id_queue_key(id);
                break;
            }
            case CacheKind::Security: qkey = "S:" + invalidation.key; break;
        }
        if (!revisions.observe(qkey, invalidation.revision)) {
            continue;  // echo of our own recent write (or an already-processed event) -- nothing to do
        }
        if (prewarming) {
            if (invalidation.cache_kind == CacheKind::Name) {
                name_cache.erase<NameTag>(invalidation.key);
                if (invalidation.is_put) {
                    name_cache.emplace(NameEntry{invalidation.key, invalidation.value});
                    std::cout << "[server] prewarmed name=\"" << invalidation.key << "\" from NATS\n";
                } else {
                    name_cache.emplace(NameEntry{invalidation.key, {}, false});
                }
            } else if (invalidation.cache_kind == CacheKind::Id) {
                id_cache.erase<IdTag>(id);
                if (invalidation.is_put) {
                    id_cache.emplace(IdEntry{id, invalidation.value});
                    std::cout << "[server] prewarmed id=" << id << " from NATS\n";
                } else {
                    id_cache.emplace(IdEntry{id, {}, false});
                }
            } else {
                const auto fields = split_security_key(invalidation.key);
                security_cache.erase<SecurityKeyTag>(boost::make_tuple(fields[0], fields[1], fields[2], fields[3], fields[4]));
                if (invalidation.is_put) {
                    security_cache.emplace(
                        SecurityEntry{fields[0], fields[1], fields[2], fields[3], fields[4], invalidation.value});
                    std::cout << "[server] prewarmed security=\"" << invalidation.key << "\" from NATS\n";
                } else {
                    security_cache.emplace(SecurityEntry{fields[0], fields[1], fields[2], fields[3], fields[4], {}, false});
                }
            }
            continue;
        }
        if (invalidation.cache_kind == CacheKind::Name) {
            if (name_cache.erase<NameTag>(invalidation.key)) {
                std::cout << "[server] invalidated name=\"" << invalidation.key
                          << "\" (external write, revision " << invalidation.revision << ")\n";
            }
        } else if (invalidation.cache_kind == CacheKind::Id) {
            if (id_cache.erase<IdTag>(id)) {
                std::cout << "[server] invalidated id=" << id << " (external write, revision "
                          << invalidation.revision << ")\n";
            }
        } else {
            const auto fields = split_security_key(invalidation.key);
            if (security_cache.erase<SecurityKeyTag>(
                    boost::make_tuple(fields[0], fields[1], fields[2], fields[3], fields[4]))) {
                std::cout << "[server] invalidated security=\"" << invalidation.key
                          << "\" (external write, revision " << invalidation.revision << ")\n";
            }
        }
    }
}

// One main-loop cycle's worth of NATS results: responds to every deferred
// request whose NATS operation finished, then applies every kv_watch event.
// Shared by all three transports' main loops (and the tests).
//
// Two things here keep a value that was read (or written) just before
// someone else's write from being cached *after* that write's invalidation
// was already applied -- which would leave it stale, and since every hit
// refreshes the TTL, stale for as long as the key stays popular:
//   - Invalidations are drained BEFORE completions but applied after them.
//     A completion that was queued ahead of an invalidation is then always
//     applied ahead of it too; draining the other way around leaves a window
//     between the two drains where that order flips.
//   - If the watch event was applied in an earlier cycle, RevisionTracker
//     already knows a newer revision than the completion carries, so what
//     `apply` just cached is dropped again. The requester still gets the
//     response: the value was current when NATS answered.
inline void process_nats_events(NameCache& name_cache, IdCache& id_cache, SecurityCache& security_cache,
                                RevisionTracker& revisions, CompletionQueue& completions,
                                InvalidationQueue& invalidations, KeyOperationQueue& key_queue,
                                std::chrono::steady_clock::time_point prewarm_deadline) {
    auto pending_invalidations = invalidations.drain();

    auto record_revision = [&](const std::string& queue_key, std::uint64_t revision) {
        if (revisions.is_stale(queue_key, revision)) {
            evict_by_queue_key(name_cache, id_cache, security_cache, queue_key);
        } else {
            // So the watch echo of this exact write/read doesn't also
            // trigger a redundant invalidation.
            revisions.observe(queue_key, revision);
        }
    };

    for (auto& completion : completions.drain()) {
        const auto response_bytes = completion.apply(name_cache, id_cache, security_cache);
        const auto status = static_cast<wire::Status>(response_bytes[0]);
        std::cout << "[server] " << completion.description << " -> "
                  << (status == wire::Status::Ok         ? "ok (NATS)"
                      : status == wire::Status::NotFound ? "not found (local miss, NATS miss)"
                                                         : "error (NATS)")
                  << "\n";
        if (completion.has_revision) {
            record_revision(completion.queue_key, completion.revision);
        }
        for (const auto& [queue_key, revision] : completion.entry_revisions) {
            record_revision(queue_key, revision);
        }
        respond(*completion.active_request, response_bytes);
        // Releases the per-key slot so the next queued operation (if any)
        // for the same key only starts now, after this completion's cache
        // mutation and response are both done.
        key_queue.complete(completion.queue_key);
    }

    apply_pending_invalidations(name_cache, id_cache, security_cache, revisions, std::move(pending_invalidations),
                                prewarm_deadline);
}

}  // namespace poc
