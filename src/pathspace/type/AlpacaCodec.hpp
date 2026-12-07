#pragma once
// Alpaca payload codec: the default serializer for NodeData's generic (non-POD) lane.
//
// Only type/serialization.hpp should include this header. It encodes/decodes the payload that
// follows the SP::Header frame; the frame itself is owned by serialization.hpp. The wire format
// is Alpaca's options::none encoding of SP::Wrapper<T> (see docs/Plan_Reflection_Serialization.md).

#include "core/Error.hpp"
#include "type/SlidingBuffer.hpp"

#include "alpaca/alpaca.h"

#include <cstdint>
#include <expected>
#include <new>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace SP {

// Alpaca serializes a one-field aggregate around the value so fundamentals and aggregates share
// one entry point (alpaca::serialize<Wrapper<T>, 1>).
template <typename T>
struct Wrapper {
    T obj;
};

namespace alpaca_codec {

template <typename T>
inline auto encodePayload(T const& obj, SlidingBuffer& buffer) -> std::optional<Error> {
    try {
        Wrapper<T> wrapper{static_cast<T const&>(obj)};
        std::vector<uint8_t> tempBuffer;
        (void)alpaca::serialize<Wrapper<T>, 1>(wrapper, tempBuffer);
        if (!tempBuffer.empty()) {
            buffer.append(tempBuffer.data(), tempBuffer.size());
        }
        return std::nullopt;
    } catch (std::bad_alloc const&) {
        throw; // allocation failure is reported by the space operation (Error::Code::OutOfMemory)
    } catch (const std::exception& e) {
        return Error{
            Error::Code::SerializationFunctionMissing,
            std::string("Serialization failed: ") + e.what()};
    }
}

// Decodes a non-empty payload. Alpaca silently default-fills fields when it runs out of input, so
// the payload is re-encoded and rejected unless it is exactly the canonical encoding.
template <typename T>
inline auto decodePayload(std::span<uint8_t const> payload) -> Expected<T> {
    try {
        if constexpr (std::is_default_constructible_v<T>) {
            std::vector<uint8_t> expectedSizeBuffer;
            (void)alpaca::serialize<Wrapper<T>, 1>(Wrapper<T>{}, expectedSizeBuffer);
            if (!expectedSizeBuffer.empty() && payload.size() < expectedSizeBuffer.size()) {
                return std::unexpected(
                    Error{Error::Code::UnserializableType, "Encoded payload shorter than expected"});
            }
        }

        std::vector<uint8_t> tempBuffer(payload.begin(), payload.end());

        std::error_code ec;
        auto const      wrapper = alpaca::deserialize<Wrapper<T>, 1>(tempBuffer, ec);
        if (ec) {
            return std::unexpected(Error{Error::Code::UnserializableType, ec.message()});
        }

        std::vector<uint8_t> canonicalBuffer;
        (void)alpaca::serialize<Wrapper<T>, 1>(wrapper, canonicalBuffer);
        if (canonicalBuffer.size() != tempBuffer.size()) {
            return std::unexpected(Error{Error::Code::UnserializableType, "Encoded payload size mismatch"});
        }

        return wrapper.obj;
    } catch (std::bad_alloc const&) {
        throw; // allocation failure is reported by the space operation (Error::Code::OutOfMemory)
    } catch (const std::exception& e) {
        return std::unexpected(Error{
            Error::Code::UnserializableType,
            std::string("Deserialization failed: ") + e.what()});
    }
}

} // namespace alpaca_codec
} // namespace SP
