#pragma once
// Generic-lane value serialization for NodeData.
//
// This header is the single point that picks the payload codec; everything else goes through
// SP::serialize / SP::deserialize / SP::deserialize_pop. Each value is framed as
//   [SP::Header{uint32_t size} (host byte order)][size payload bytes]
// and the payload is produced by one of two codecs with the same wire format:
//   - type/AlpacaCodec.hpp      always available, the default;
//   - type/ReflectionCodec.hpp  C++26 static reflection, compiled in only when the build sets
//                               PATHSPACE_REFLECTION_SERIALIZATION (CMake option of the same name).
// See docs/Plan_Reflection_Serialization.md for the plan and the triggers for flipping the default.

#include "core/Error.hpp"
#include "type/AlpacaCodec.hpp"
#include "type/SlidingBuffer.hpp"

#if defined(PATHSPACE_REFLECTION_SERIALIZATION) && PATHSPACE_REFLECTION_SERIALIZATION
#include "type/ReflectionCodec.hpp"
#define PATHSPACE_HAS_REFLECTION_CODEC 1
#else
#define PATHSPACE_HAS_REFLECTION_CODEC 0
#endif

#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <type_traits>
#include <utility>

namespace SP {

struct Header {
    uint32_t size = 0;
};

// Customization point: specialize to true for a type that must keep using Alpaca even in a
// reflection build -- e.g. a type with hand-written alpaca::serialize/deserialize specializations,
// which the reflection codec would otherwise bypass. No effect in the default (Alpaca-only) build.
template <typename T>
inline constexpr bool PreferAlpacaCodec = false;

// True when values of T are encoded by the reflection codec in this build.
template <typename T>
inline constexpr bool UsesReflectionCodec = [] {
#if PATHSPACE_HAS_REFLECTION_CODEC
    return !PreferAlpacaCodec<T> && reflection_codec::codable<T>();
#else
    return false;
#endif
}();

namespace detail {

template <typename T>
inline auto encodePayload(T const& obj, SlidingBuffer& buffer) -> std::optional<Error> {
#if PATHSPACE_HAS_REFLECTION_CODEC
    if constexpr (UsesReflectionCodec<T>) {
        return reflection_codec::encodePayload(obj, buffer);
    } else {
        return alpaca_codec::encodePayload(obj, buffer);
    }
#else
    return alpaca_codec::encodePayload(obj, buffer);
#endif
}

template <typename T>
inline auto decodePayload(std::span<uint8_t const> payload) -> Expected<T> {
#if PATHSPACE_HAS_REFLECTION_CODEC
    if constexpr (UsesReflectionCodec<T>) {
        return reflection_codec::decodePayload<T>(payload);
    } else {
        return alpaca_codec::decodePayload<T>(payload);
    }
#else
    return alpaca_codec::decodePayload<T>(payload);
#endif
}

template <typename T>
inline auto serializeFramed(T const& obj, SlidingBuffer& buffer) -> std::optional<Error> {
    // Reserve the header, encode the payload behind it, then patch the size in. A failed encode
    // drops whatever it wrote so the buffer is left as it was.
    size_t const frameStart = buffer.rawSize();
    Header       header{};
    buffer.append(reinterpret_cast<uint8_t const*>(&header), sizeof(header));
    std::optional<Error> error;
    try {
        error = encodePayload(obj, buffer);
    } catch (...) {
        buffer.truncateRaw(frameStart);
        throw;
    }
    if (error) {
        buffer.truncateRaw(frameStart);
        return error;
    }
    header.size = static_cast<uint32_t>(buffer.rawSize() - frameStart - sizeof(header));
    std::memcpy(buffer.rawDataMutable().data() + frameStart, &header, sizeof(header));
    return std::nullopt;
}

// Decodes the frame at the front of `buffer`; returns the value and the frame's total size.
template <typename T>
inline auto deserializeFramed(SlidingBuffer const& buffer) -> Expected<std::pair<T, size_t>> {
    if (buffer.size() < sizeof(Header)) {
        return std::unexpected(Error{Error::Code::MalformedInput, "Buffer too small for header"});
    }

    Header header{};
    std::memcpy(&header, buffer.data(), sizeof(header));
    size_t const totalSize = sizeof(header) + header.size;
    if (buffer.size() < totalSize) {
        return std::unexpected(Error{Error::Code::MalformedInput, "Buffer too small for data"});
    }

    // An empty payload decodes to a default-constructed value (an empty aggregate encodes to
    // nothing, and older payloads may omit trailing defaults entirely).
    if (header.size == 0) {
        if constexpr (std::is_default_constructible_v<T>) {
            return std::pair<T, size_t>{T{}, totalSize};
        }
        return std::unexpected(
            Error{Error::Code::UnserializableType, "Zero-length payload for non-default-constructible type"});
    }

    auto decoded = decodePayload<T>(std::span<uint8_t const>{buffer.data() + sizeof(header), header.size});
    if (!decoded) {
        return std::unexpected(std::move(decoded.error()));
    }
    return std::pair<T, size_t>{std::move(*decoded), totalSize};
}

} // namespace detail

template <typename T>
inline auto serialize(T const& obj, SlidingBuffer& buffer) -> std::optional<Error> {
    return detail::serializeFramed<T>(obj, buffer);
}

template <typename T>
inline auto deserialize(SlidingBuffer const& buffer) -> Expected<T> {
    auto decoded = detail::deserializeFramed<T>(buffer);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    return std::move(decoded->first);
}

template <typename T>
inline auto deserialize_pop(SlidingBuffer& buffer) -> Expected<T> {
    auto decoded = detail::deserializeFramed<T>(buffer);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    buffer.advance(decoded->second);
    return std::move(decoded->first);
}

} // namespace SP
