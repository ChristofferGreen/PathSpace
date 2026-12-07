#pragma once
// C++26 static-reflection payload codec (P2996).
//
// Prototype behind the PATHSPACE_REFLECTION_SERIALIZATION build option; only
// type/serialization.hpp should include this header. It walks aggregates with
// std::meta::nonstatic_data_members_of instead of Alpaca's structured-binding arity tricks, and
// writes straight into the destination SlidingBuffer / reads straight from the source span, so no
// temporary vectors or canonical re-encode pass are needed.
//
// Wire format: byte-for-byte identical to Alpaca's options::none encoding of SP::Wrapper<T> for
// every value Alpaca itself round-trips (docs/Plan_Reflection_Serialization.md). That keeps the
// two codecs interchangeable per value: a type this codec does not support (codable<T>() is
// false) is routed to Alpaca by serialization.hpp without changing what lands in the buffer.
// The decoder is strict: truncated input, trailing bytes, non-canonical varints and out-of-range
// integers are errors, which is what the Alpaca path enforces with its re-encode check.

#if !defined(__cpp_impl_reflection)
#error "type/ReflectionCodec.hpp needs C++26 reflection (e.g. GCC 16 with -std=c++26 -freflection)"
#endif

#include "core/Error.hpp"
#include "type/SlidingBuffer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <meta>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace SP {

namespace reflection_codec {

// ---- type classification (mirrors the set of types Alpaca supports) ----

// Written as raw native bytes by Alpaca (to_bytes "write as is" overload set).
template <typename T>
inline constexpr bool IsRawScalar
    = std::is_same_v<T, bool> || std::is_same_v<T, char> || std::is_same_v<T, wchar_t>
      || std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t> || std::is_same_v<T, uint8_t>
      || std::is_same_v<T, int8_t> || std::is_same_v<T, uint16_t> || std::is_same_v<T, int16_t>
      || std::is_same_v<T, float> || std::is_same_v<T, double>;

// Written as Alpaca's variable-length integers. Exact type matches, as in Alpaca: `long` on
// macOS and `long long` on Linux are not in this set and fall back to Alpaca (which rejects them).
template <typename T>
inline constexpr bool IsVarint = std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t>
                                 || std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>
                                 || std::is_same_v<T, std::size_t>;

template <typename T>
struct IsStdString : std::false_type {};
template <typename C>
struct IsStdString<std::basic_string<C>> : std::bool_constant<IsRawScalar<C>> {};

template <typename T>
struct IsStdVector : std::false_type {};
template <typename E>
struct IsStdVector<std::vector<E>> : std::true_type {};
// Alpaca cannot encode std::vector<bool> with libc++ (bit-reference proxies); leave it to Alpaca
// so both builds accept and reject the same types.
template <>
struct IsStdVector<std::vector<bool>> : std::false_type {};

template <typename T>
struct IsStdArray : std::false_type {};
template <typename E, std::size_t N>
struct IsStdArray<std::array<E, N>> : std::true_type {};

template <typename T>
struct IsStdOptional : std::false_type {};
template <typename E>
struct IsStdOptional<std::optional<E>> : std::true_type {};

template <typename T>
struct IsStdPair : std::false_type {};
template <typename A, typename B>
struct IsStdPair<std::pair<A, B>> : std::true_type {};

template <typename T>
consteval auto codable() -> bool;

// Members are addressed by index through a pack expansion rather than `template for` over
// std::define_static_array(...): GCC 16.2 folds the static arrays of two same-named local classes
// with identical member names into one (they mangle alike), so the second class would be walked
// with the first one's member reflections. Index-based access has no such shared object.
inline constexpr auto MemberAccess = std::meta::access_context::unchecked();

template <typename T>
consteval auto memberCount() -> std::size_t {
    return std::meta::nonstatic_data_members_of(^^T, MemberAccess).size();
}

template <typename T, std::size_t Index>
consteval auto memberAt() -> std::meta::info {
    return std::meta::nonstatic_data_members_of(^^T, MemberAccess)[Index];
}

template <typename T>
using MemberIndices = std::make_index_sequence<memberCount<T>()>;

template <typename T, std::size_t Index>
consteval auto memberCodable() -> bool {
    constexpr auto member = memberAt<T, Index>();
    using Member          = typename[:std::meta::type_of(member):];
    if constexpr (std::meta::is_bit_field(member) || std::is_reference_v<Member> || std::is_const_v<Member>) {
        return false;
    } else {
        return codable<Member>();
    }
}

template <typename T>
consteval auto aggregateCodable() -> bool {
    if (!std::meta::bases_of(^^T, MemberAccess).empty()) {
        return false; // Alpaca's arity detection does not model base subobjects
    }
    return []<std::size_t... Index>(std::index_sequence<Index...>) {
        return (true && ... && memberCodable<T, Index>());
    }(MemberIndices<T>{});
}

template <typename T>
consteval auto codable() -> bool {
    if constexpr (IsRawScalar<T> || IsVarint<T>) {
        return true;
    } else if constexpr (std::is_enum_v<T>) {
        return codable<std::underlying_type_t<T>>();
    } else if constexpr (IsStdString<T>::value) {
        return true;
    } else if constexpr (IsStdVector<T>::value || IsStdArray<T>::value || IsStdOptional<T>::value) {
        using Element = typename T::value_type;
        return std::is_default_constructible_v<Element> && codable<Element>();
    } else if constexpr (IsStdPair<T>::value) {
        return std::is_default_constructible_v<typename T::first_type>
               && std::is_default_constructible_v<typename T::second_type>
               && codable<typename T::first_type>() && codable<typename T::second_type>();
    } else if constexpr (std::is_class_v<T> && std::is_aggregate_v<T> && std::is_default_constructible_v<T>) {
        return aggregateCodable<T>();
    } else {
        return false;
    }
}

// ---- encoding ----

// Batches small writes into a stack chunk so the SlidingBuffer sees few appends.
class ByteSink {
public:
    explicit ByteSink(SlidingBuffer& destination) noexcept : out(destination) {}
    ByteSink(ByteSink const&)                    = delete;
    auto operator=(ByteSink const&) -> ByteSink& = delete;
    ~ByteSink()                                  = default;

    auto put(uint8_t byte) -> void {
        if (this->used == this->chunk.size()) {
            this->flush();
        }
        this->chunk[this->used++] = byte;
    }

    auto put(void const* bytes, std::size_t count) -> void {
        if (count > this->chunk.size() - this->used) {
            this->flush();
            if (count > this->chunk.size()) {
                this->out.append(static_cast<uint8_t const*>(bytes), count);
                return;
            }
        }
        std::memcpy(this->chunk.data() + this->used, bytes, count);
        this->used += count;
    }

    auto flush() -> void {
        if (this->used != 0) {
            this->out.append(this->chunk.data(), this->used);
            this->used = 0;
        }
    }

private:
    SlidingBuffer&               out;
    std::array<uint8_t, 256>     chunk{};
    std::size_t                  used = 0;
};

template <typename U>
inline auto encodeUnsignedVarint(U value, ByteSink& sink) -> void {
    while (value > 127U) {
        sink.put(static_cast<uint8_t>((value & 127U) | 128U));
        value >>= 7U;
    }
    sink.put(static_cast<uint8_t>(value));
}

// Alpaca's signed varint: the first byte holds the sign (bit 7), a continuation flag (bit 6) and
// the low six bits of the magnitude; when the magnitude exceeds 63 the full magnitude follows as
// an unsigned varint.
template <typename S>
inline auto encodeSignedVarint(S value, ByteSink& sink) -> void {
    using U             = std::make_unsigned_t<S>;
    bool const negative = value < 0;
    U const    magnitude = negative ? static_cast<U>(U{0} - static_cast<U>(value)) : static_cast<U>(value);
    auto       first     = static_cast<uint8_t>(negative ? 0x80U : 0U);
    if (magnitude > 63U) {
        sink.put(static_cast<uint8_t>(first | static_cast<uint8_t>(magnitude & 63U) | 0x40U));
        encodeUnsignedVarint(magnitude, sink);
    } else {
        sink.put(static_cast<uint8_t>(first | static_cast<uint8_t>(magnitude)));
    }
}

template <typename T>
auto encode(T const& value, ByteSink& sink) -> void;

template <typename T>
auto encodeAggregate(T const& value, ByteSink& sink) -> void {
    [&]<std::size_t... Index>(std::index_sequence<Index...>) {
        (encode(value.[:memberAt<T, Index>():], sink), ...);
    }(MemberIndices<T>{});
}

template <typename T>
auto encode(T const& value, ByteSink& sink) -> void {
    if constexpr (IsRawScalar<T>) {
        sink.put(&value, sizeof(T));
    } else if constexpr (IsVarint<T>) {
        if constexpr (std::is_signed_v<T>) {
            encodeSignedVarint(value, sink);
        } else {
            encodeUnsignedVarint(value, sink);
        }
    } else if constexpr (std::is_enum_v<T>) {
        encode(static_cast<std::underlying_type_t<T>>(value), sink);
    } else if constexpr (IsStdString<T>::value) {
        encode(static_cast<std::size_t>(value.size()), sink);
        sink.put(value.data(), value.size() * sizeof(typename T::value_type));
    } else if constexpr (IsStdVector<T>::value) {
        encode(static_cast<std::size_t>(value.size()), sink);
        for (auto const& element : value) {
            encode(element, sink);
        }
    } else if constexpr (IsStdArray<T>::value) {
        for (auto const& element : value) {
            encode(element, sink);
        }
    } else if constexpr (IsStdOptional<T>::value) {
        encode(value.has_value(), sink);
        if (value.has_value()) {
            encode(*value, sink);
        }
    } else if constexpr (IsStdPair<T>::value) {
        encode(value.first, sink);
        encode(value.second, sink);
    } else {
        encodeAggregate(value, sink);
    }
}

// ---- decoding ----

enum class DecodeFailure : uint8_t {
    Truncated, // ran out of payload bytes
    Invalid,   // bytes present but not a canonical encoding of the type
};

class ByteSource {
public:
    explicit ByteSource(std::span<uint8_t const> input) noexcept : bytes(input) {}

    [[nodiscard]] auto remaining() const noexcept -> std::size_t {
        return this->bytes.size() - this->position;
    }

    [[nodiscard]] auto take(void* destination, std::size_t count) noexcept -> bool {
        if (count > this->remaining()) {
            this->fail(DecodeFailure::Truncated);
            return false;
        }
        if (count != 0) {
            std::memcpy(destination, this->bytes.data() + this->position, count);
        }
        this->position += count;
        return true;
    }

    [[nodiscard]] auto takeByte(uint8_t& byte) noexcept -> bool {
        return this->take(&byte, 1);
    }

    auto fail(DecodeFailure why) noexcept -> void {
        if (!this->failure) {
            this->failure = why;
        }
    }

    [[nodiscard]] auto failed() const noexcept -> std::optional<DecodeFailure> {
        return this->failure;
    }

private:
    std::span<uint8_t const>     bytes;
    std::size_t                  position = 0;
    std::optional<DecodeFailure> failure;
};

// Reads an unsigned varint into a 64-bit accumulator, rejecting overlong (non-canonical) forms
// and values that do not fit in 64 bits.
inline auto decodeUnsignedVarint(ByteSource& source, uint64_t& value) noexcept -> bool {
    value = 0;
    for (unsigned shift = 0;; shift += 7U) {
        uint8_t byte = 0;
        if (!source.takeByte(byte)) {
            return false;
        }
        uint64_t const payload = byte & 127U;
        if (shift >= 64U || (shift == 63U && payload > 1U)) {
            source.fail(DecodeFailure::Invalid);
            return false;
        }
        value |= payload << shift;
        if ((byte & 128U) == 0U) {
            if (byte == 0U && shift != 0U) {
                source.fail(DecodeFailure::Invalid); // trailing zero group: not canonical
                return false;
            }
            return true;
        }
    }
}

template <typename U>
inline auto decodeUnsigned(ByteSource& source, U& value) noexcept -> bool {
    uint64_t wide = 0;
    if (!decodeUnsignedVarint(source, wide)) {
        return false;
    }
    if (wide > static_cast<uint64_t>(std::numeric_limits<U>::max())) {
        source.fail(DecodeFailure::Invalid);
        return false;
    }
    value = static_cast<U>(wide);
    return true;
}

template <typename S>
inline auto decodeSigned(ByteSource& source, S& value) noexcept -> bool {
    using U       = std::make_unsigned_t<S>;
    uint8_t first = 0;
    if (!source.takeByte(first)) {
        return false;
    }
    bool const negative  = (first & 0x80U) != 0U;
    bool const multibyte = (first & 0x40U) != 0U;
    uint64_t   magnitude = first & 63U;
    if (multibyte) {
        uint64_t rest = 0;
        if (!decodeUnsignedVarint(source, rest)) {
            return false;
        }
        // Alpaca repeats the full magnitude after the first byte; it must agree with the low
        // six bits already read and must need the extra bytes at all.
        if ((rest & 63U) != magnitude || rest <= 63U) {
            source.fail(DecodeFailure::Invalid);
            return false;
        }
        magnitude = rest;
    } else if (negative && magnitude == 0U) {
        source.fail(DecodeFailure::Invalid); // negative zero is never produced
        return false;
    }
    auto const limit = static_cast<uint64_t>(std::numeric_limits<S>::max()) + (negative ? 1U : 0U);
    if (magnitude > limit) {
        source.fail(DecodeFailure::Invalid);
        return false;
    }
    auto const bits = static_cast<U>(magnitude);
    value           = negative ? static_cast<S>(U{0} - bits) : static_cast<S>(bits);
    return true;
}

template <typename T>
auto decode(T& value, ByteSource& source) -> bool;

template <typename T>
auto decodeAggregate(T& value, ByteSource& source) -> bool {
    return [&]<std::size_t... Index>(std::index_sequence<Index...>) {
        return (true && ... && decode(value.[:memberAt<T, Index>():], source));
    }(MemberIndices<T>{});
}

// A length prefix can never exceed the bytes left (every element takes at least one byte, or the
// type is empty and Alpaca would refuse it the same way); this also bounds the allocation.
inline auto decodeLength(ByteSource& source, std::size_t& length) noexcept -> bool {
    if (!decodeUnsigned(source, length)) {
        return false;
    }
    if (length > source.remaining()) {
        source.fail(DecodeFailure::Truncated);
        return false;
    }
    return true;
}

template <typename T>
auto decode(T& value, ByteSource& source) -> bool {
    if constexpr (std::is_same_v<T, bool>) {
        uint8_t byte = 0;
        if (!source.takeByte(byte)) {
            return false;
        }
        if (byte > 1U) {
            source.fail(DecodeFailure::Invalid);
            return false;
        }
        value = byte != 0U;
        return true;
    } else if constexpr (IsRawScalar<T>) {
        return source.take(&value, sizeof(T));
    } else if constexpr (IsVarint<T>) {
        if constexpr (std::is_signed_v<T>) {
            return decodeSigned(source, value);
        } else {
            return decodeUnsigned(source, value);
        }
    } else if constexpr (std::is_enum_v<T>) {
        std::underlying_type_t<T> underlying{};
        if (!decode(underlying, source)) {
            return false;
        }
        value = static_cast<T>(underlying);
        return true;
    } else if constexpr (IsStdString<T>::value) {
        std::size_t length = 0;
        if (!decodeLength(source, length)) {
            return false;
        }
        using Char = typename T::value_type;
        if (length > source.remaining() / sizeof(Char)) {
            source.fail(DecodeFailure::Truncated);
            return false;
        }
        value.resize(length);
        return source.take(value.data(), length * sizeof(Char));
    } else if constexpr (IsStdVector<T>::value) {
        std::size_t length = 0;
        if (!decodeLength(source, length)) {
            return false;
        }
        value.clear();
        value.reserve(length);
        for (std::size_t i = 0; i < length; ++i) {
            typename T::value_type element{};
            if (!decode(element, source)) {
                return false;
            }
            value.push_back(std::move(element));
        }
        return true;
    } else if constexpr (IsStdArray<T>::value) {
        for (auto& element : value) {
            if (!decode(element, source)) {
                return false;
            }
        }
        return true;
    } else if constexpr (IsStdOptional<T>::value) {
        bool present = false;
        if (!decode(present, source)) {
            return false;
        }
        if (!present) {
            value.reset();
            return true;
        }
        return decode(value.emplace(), source);
    } else if constexpr (IsStdPair<T>::value) {
        return decode(value.first, source) && decode(value.second, source);
    } else {
        return decodeAggregate(value, source);
    }
}

template <typename T>
inline auto encodePayload(T const& obj, SlidingBuffer& buffer) -> std::optional<Error> {
    ByteSink sink{buffer};
    encode(obj, sink);
    sink.flush();
    return std::nullopt;
}

template <typename T>
inline auto decodePayload(std::span<uint8_t const> payload) -> Expected<T> {
    ByteSource source{payload};
    T          value{};
    if (!decode(value, source)) {
        bool const truncated = source.failed() == DecodeFailure::Truncated;
        return std::unexpected(Error{
            Error::Code::UnserializableType,
            truncated ? "Encoded payload shorter than expected" : "Encoded payload is not a valid encoding"});
    }
    if (source.remaining() != 0) {
        return std::unexpected(Error{Error::Code::UnserializableType, "Encoded payload size mismatch"});
    }
    return value;
}

} // namespace reflection_codec
} // namespace SP
