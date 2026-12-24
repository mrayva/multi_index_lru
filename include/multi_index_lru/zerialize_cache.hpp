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

/// @file multi_index_lru/zerialize_cache.hpp
/// @brief LRU cache for zerialize data with compile-time index configuration

#include <multi_index_lru/container.hpp>
#include <multi_index_lru/expirable_container.hpp>
#include <multi_index_lru/zerialize_entry.hpp>

#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace multi_index_lru {

/// @brief Concept for zerialize deserializer
///
/// `d["field"]`'s result type is intentionally unconstrained here, matching
/// zerialize's own `Reader` concept (`concepts.hpp`): "lightweight subviews
/// [may be] returned by operator[]" rather than the deserializer's own
/// type. `zerialize::Zera::Deserializer` (`zera::ZeraDeserializer`) is a
/// real example -- its `operator[]` (inherited from `ZeraViewBase`) returns
/// a distinct `ZeraValue` subview type, not `ZeraDeserializer` itself.
/// Requiring `convertible_to<D>` here would reject that legitimate,
/// shipped backend even though every extractor below only ever calls
/// `.asInt64()`/`.asString()`/etc. on whatever `operator[]` returns, never
/// requires the result to *be* `D`.
template <typename D>
concept ZerializeDeserializer = requires(D d, std::span<const uint8_t> data) {
    D(data);
    d["field"];
    { d.isMap() } -> std::same_as<bool>;
};

/// @brief Key extractor functor for use with boost::multi_index
/// @tparam N Index of the key in the tuple
template <std::size_t N, typename Entry>
struct key {
    using key_type = std::tuple_element_t<N, typename Entry::keys_type>;
    using result_type = const key_type&;

    result_type operator()(const Entry& entry) const {
        return std::get<N>(entry.keys);
    }
};

/// @brief Key extractor that works through TimestampedValue wrapper
/// @tparam N Index of the key in the tuple
/// @tparam Entry The underlying ZerializeEntry type (without TimestampedValue wrapper)
///
/// Use this with ExpirableContainer which wraps entries in TimestampedValue.
template <std::size_t N, typename Entry>
struct timestamped_key {
    using key_type = std::tuple_element_t<N, typename Entry::keys_type>;
    using result_type = const key_type&;

    // Extract from TimestampedValue<Entry>
    template <typename TimestampedEntry>
        requires requires(const TimestampedEntry& t) { t.value.keys; }
    result_type operator()(const TimestampedEntry& wrapped) const {
        return std::get<N>(wrapped.value.keys);
    }

    // Also support direct Entry access (for flexibility)
    result_type operator()(const Entry& entry) const {
        return std::get<N>(entry.keys);
    }
};

/// @brief Builder for creating ZerializeEntry from deserializer
/// @tparam Entry The ZerializeEntry type
/// @tparam Extractors Pack of field extractor functions
template <typename Entry, typename... Extractors>
class EntryBuilder {
public:
    using keys_type = typename Entry::keys_type;

    explicit EntryBuilder(Extractors... extractors)
        : extractors_(std::move(extractors)...) {}

    /// @brief Build entry from raw data using deserializer
    /// @tparam Deserializer zerialize deserializer type
    template <ZerializeDeserializer Deserializer>
    Entry build(std::span<const uint8_t> data) const {
        Deserializer reader(data);
        return build_impl(reader, data, std::index_sequence_for<Extractors...>{});
    }

    /// @brief Build entry from existing deserializer + data
    template <ZerializeDeserializer Deserializer>
    Entry build(const Deserializer& reader, std::span<const uint8_t> data) const {
        return build_impl(reader, data, std::index_sequence_for<Extractors...>{});
    }

private:
    template <typename Deserializer, std::size_t... Is>
    Entry build_impl(const Deserializer& reader, std::span<const uint8_t> data,
                     std::index_sequence<Is...>) const {
        return Entry(
            keys_type(std::get<Is>(extractors_)(reader)...),
            data
        );
    }

    std::tuple<Extractors...> extractors_;
};

/// @brief Create an entry builder with field extractors
/// @tparam Entry ZerializeEntry type
/// @param extractors Lambda/function objects that extract each key from deserializer
template <typename Entry, typename... Extractors>
auto make_entry_builder(Extractors... extractors) {
    return EntryBuilder<Entry, Extractors...>(std::move(extractors)...);
}

namespace detail {

/// Converts a deserializer (or subview) to the key type T
template <typename T, typename View>
T extract_as(const View& value) {
    if constexpr (std::is_same_v<T, int64_t>) {
        return value.asInt64();
    } else if constexpr (std::is_same_v<T, int32_t>) {
        return value.asInt32();
    } else if constexpr (std::is_same_v<T, uint64_t>) {
        return value.asUInt64();
    } else if constexpr (std::is_same_v<T, uint32_t>) {
        return value.asUInt32();
    } else if constexpr (std::is_same_v<T, std::string>) {
        return value.asString();
    } else if constexpr (std::is_same_v<T, double>) {
        return value.asDouble();
    } else if constexpr (std::is_same_v<T, bool>) {
        return value.asBool();
    } else {
        static_assert(sizeof(T) == 0, "Unsupported field type");
    }
}

}  // namespace detail

/// @brief Field extractor helper - extracts a field by name and converts to type T
/// @tparam T Target type
template <typename T>
struct field {
    std::string name;

    explicit field(std::string field_name) : name(std::move(field_name)) {}

    template <typename Deserializer>
    T operator()(const Deserializer& reader) const {
        return detail::extract_as<T>(reader[name]);
    }
};

/// @brief Helper to create field extractors
template <typename T>
field<T> make_field(std::string name) {
    return field<T>(std::move(name));
}

// Convenience aliases for common field types
inline auto int64_field(std::string name) { return field<int64_t>(std::move(name)); }
inline auto int32_field(std::string name) { return field<int32_t>(std::move(name)); }
inline auto uint64_field(std::string name) { return field<uint64_t>(std::move(name)); }
inline auto uint32_field(std::string name) { return field<uint32_t>(std::move(name)); }
inline auto string_field(std::string name) { return field<std::string>(std::move(name)); }
inline auto double_field(std::string name) { return field<double>(std::move(name)); }
inline auto bool_field(std::string name) { return field<bool>(std::move(name)); }

/// @brief Nested field extractor - accesses nested fields like reader["a"]["b"]["c"]
template <typename T>
struct nested_field {
    std::vector<std::string> path;

    explicit nested_field(std::initializer_list<std::string> field_path)
        : path(field_path) {}

    template <typename... Names>
    explicit nested_field(Names... names) : path{std::string(names)...} {}

    template <typename Deserializer>
    T operator()(const Deserializer& reader) const {
        return extract(reader, 0);
    }

private:
    // Recursive rather than reassigning one `current` variable: operator[]
    // may return a different type than the reader it was called on (see
    // ZerializeDeserializer above), so each level needs its own variable.
    template <typename View>
    T extract(const View& view, std::size_t depth) const {
        if (depth == path.size()) {
            return detail::extract_as<T>(view);
        }
        return extract(view[path[depth]], depth + 1);
    }
};

}  // namespace multi_index_lru
