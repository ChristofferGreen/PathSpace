#include "third_party/doctest.h"

#include "PathSpace.hpp"
#include "core/Error.hpp"
#include "type/SlidingBuffer.hpp"
#include "type/serialization.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// Codec-agnostic serialization contract. Every case here runs in both builds: the default
// (Alpaca) one and PATHSPACE_REFLECTION_SERIALIZATION=ON (C++26 reflection codec). The golden
// byte vectors pin the shared wire format, so a reflection build that drifted from Alpaca's
// encoding fails here. Cases that need both codecs side by side are reflection-build only.

using namespace SP;

namespace {

enum class Tint : uint16_t { Red = 1, Blue = 300 };

struct SmallRecord {
    int32_t id{0};
    double  weight{0.0};
    bool    active{false};
    auto operator==(SmallRecord const&) const -> bool = default;
};

struct Labelled {
    std::string          name;
    std::vector<int32_t> samples;
    auto operator==(Labelled const&) const -> bool = default;
};

struct Catalogue {
    Labelled              head;
    std::vector<Labelled> entries;
    auto operator==(Catalogue const&) const -> bool = default;
};

struct Assorted {
    std::pair<int64_t, std::string> tagged;
    Tint                            tint{Tint::Red};
    std::vector<uint8_t>            flags;
    uint64_t                        big{0};
    std::array<uint16_t, 3>         triple{};
    std::u16string                  wide;
    char                            letter{'a'};
    int8_t                          small{0};
    float                           ratio{0.0F};
    auto operator==(Assorted const&) const -> bool = default;
};

struct WithMap {
    std::map<int32_t, int32_t> table;
    auto operator==(WithMap const&) const -> bool = default;
};

auto payloadOf(SlidingBuffer const& buffer) -> std::vector<uint8_t> {
    REQUIRE(buffer.size() >= sizeof(Header));
    Header header{};
    std::memcpy(&header, buffer.data(), sizeof(header));
    REQUIRE(buffer.size() == sizeof(Header) + header.size);
    return {buffer.data() + sizeof(Header), buffer.data() + buffer.size()};
}

template <typename T>
auto encode(T const& value) -> std::vector<uint8_t> {
    SlidingBuffer buffer;
    REQUIRE_FALSE(serialize(value, buffer).has_value());
    return payloadOf(buffer);
}

template <typename T>
auto roundTrip(T const& value) -> T {
    SlidingBuffer buffer;
    REQUIRE_FALSE(serialize(value, buffer).has_value());
    auto decoded = deserialize_pop<T>(buffer);
    REQUIRE(decoded.has_value());
    CHECK(buffer.size() == 0);
    return *decoded;
}

} // namespace

TEST_SUITE_BEGIN("type.serialization.codec");

TEST_CASE("wire format matches the golden Alpaca encoding") {
    // Signed 32/64-bit integers: sign bit, continuation bit and low six bits, then the full
    // magnitude as an unsigned LEB128 when it exceeds 63.
    CHECK(encode(int32_t{5}) == std::vector<uint8_t>{0x05});
    CHECK(encode(int32_t{-70}) == std::vector<uint8_t>{0xC6, 0x46});
    CHECK(encode(uint32_t{300}) == std::vector<uint8_t>{0xAC, 0x02});
    // Strings and vectors: size_t length as a varint, then the elements.
    CHECK(encode(std::string("hi")) == std::vector<uint8_t>{0x02, 0x68, 0x69});
    CHECK(encode(std::vector<int32_t>{1, 300}) == std::vector<uint8_t>{0x02, 0x01, 0x6C, 0xAC, 0x02});
    // Aggregates: fields in declaration order; double/bool as raw host (little-endian) bytes.
    CHECK(encode(SmallRecord{42, 3.5, true})
          == std::vector<uint8_t>{0x2A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x40, 0x01});
    // Optional: presence byte, then the value.
    CHECK(encode(std::optional<int32_t>{7}) == std::vector<uint8_t>{0x01, 0x07});
    CHECK(encode(std::optional<int32_t>{}) == std::vector<uint8_t>{0x00});
    // Enums use the underlying type: uint16_t is written raw.
    CHECK(encode(Tint::Blue) == std::vector<uint8_t>{0x2C, 0x01});
}

TEST_CASE("representative values round-trip") {
    CHECK(roundTrip(int32_t{-123456}) == -123456);
    CHECK(roundTrip(std::string("payload")) == "payload");
    CHECK(roundTrip(SmallRecord{7, -2.25, true}) == SmallRecord{7, -2.25, true});

    Catalogue const catalogue{
        .head    = {"head", {1, -1, 70000}},
        .entries = {{"a", {}}, {"b", {-70000}}},
    };
    CHECK(roundTrip(catalogue) == catalogue);

    Assorted const assorted{
        .tagged = {-(int64_t{1} << 40), "tag"},
        .tint   = Tint::Blue,
        .flags  = {1, 0, 1},
        .big    = uint64_t{1} << 50,
        .triple = {1, 2, 3},
        .wide   = u"w",
        .letter = 'z',
        .small  = -3,
        .ratio  = 2.5F,
    };
    CHECK(roundTrip(assorted) == assorted);

    CHECK(roundTrip(WithMap{{{1, 2}, {3, 4}}}) == WithMap{{{1, 2}, {3, 4}}});
}

TEST_CASE("same-named local aggregates keep their own members") {
    // Regression guard: GCC 16 merges std::define_static_array results for same-named local
    // classes, so a reflection walker built on it would read the first Point's members here.
    {
        struct Point {
            int32_t x{0};
            int32_t y{0};
            auto operator==(Point const&) const -> bool = default;
        };
        CHECK(roundTrip(Point{1, 2}) == Point{1, 2});
    }
    {
        struct Point {
            int32_t x{0};
            int32_t y{0};
            auto operator==(Point const&) const -> bool = default;
        };
        CHECK(roundTrip(Point{-3, 400}) == Point{-3, 400});
    }
}

TEST_CASE("PathSpace stores aggregates through the selected codec") {
    PathSpace space;
    Catalogue const catalogue{.head = {"root", {3, 1, 4}}, .entries = {{"leaf", {1}}}};
    REQUIRE(space.insert("/codec/catalogue", catalogue).errors.empty());
    REQUIRE(space.insert("/codec/catalogue", Catalogue{.head = {"second", {}}, .entries = {}}).errors.empty());

    auto first = space.take<Catalogue>("/codec/catalogue");
    REQUIRE(first.has_value());
    CHECK(*first == catalogue);
    auto second = space.read<Catalogue>("/codec/catalogue");
    REQUIRE(second.has_value());
    CHECK(second->head.name == "second");
}

#if PATHSPACE_HAS_REFLECTION_CODEC

static_assert(UsesReflectionCodec<int32_t>);
static_assert(UsesReflectionCodec<std::string>);
static_assert(UsesReflectionCodec<Catalogue>);
static_assert(UsesReflectionCodec<Assorted>);
static_assert(!UsesReflectionCodec<WithMap>, "std::map is not modelled; it falls back to Alpaca");

namespace {
struct PinnedToAlpaca {
    int32_t value{0};
};

// Alpaca's arity detection reports zero fields when the first member is a std::optional, so
// Alpaca encodes such a struct as nothing; the reflection codec walks the real members.
struct OptionalFirst {
    std::optional<int32_t> maybe;
    int32_t                after{0};
    auto operator==(OptionalFirst const&) const -> bool = default;
};

template <typename T>
auto alpacaPayload(T const& value) -> std::vector<uint8_t> {
    SlidingBuffer buffer;
    REQUIRE_FALSE(alpaca_codec::encodePayload(value, buffer).has_value());
    return {buffer.data(), buffer.data() + buffer.size()};
}

template <typename T>
auto reflectionPayload(T const& value) -> std::vector<uint8_t> {
    SlidingBuffer buffer;
    REQUIRE_FALSE(reflection_codec::encodePayload(value, buffer).has_value());
    return {buffer.data(), buffer.data() + buffer.size()};
}

auto framed(std::vector<uint8_t> const& payload) -> SlidingBuffer {
    SlidingBuffer buffer;
    Header        header{.size = static_cast<uint32_t>(payload.size())};
    buffer.append(reinterpret_cast<uint8_t const*>(&header), sizeof(header));
    buffer.append(payload.data(), payload.size());
    return buffer;
}

template <typename T>
auto reflectionDecode(std::vector<uint8_t> const& payload) -> Expected<T> {
    return reflection_codec::decodePayload<T>(std::span<uint8_t const>{payload});
}
} // namespace

namespace SP {
template <>
inline constexpr bool PreferAlpacaCodec<PinnedToAlpaca> = true;
} // namespace SP

static_assert(!UsesReflectionCodec<PinnedToAlpaca>);

TEST_CASE("reflection codec emits Alpaca's bytes and reads Alpaca's output") {
    auto check = [](auto const& value) {
        using T          = std::remove_cvref_t<decltype(value)>;
        auto const bytes = alpacaPayload(value);
        CHECK(reflectionPayload(value) == bytes);
        auto decoded = reflectionDecode<T>(bytes);
        REQUIRE(decoded.has_value());
        CHECK(*decoded == value);
    };
    check(int32_t{0});
    check(int32_t{-63});
    check(int32_t{64});
    check(int64_t{-(int64_t{1} << 40)});
    check(uint64_t{1} << 50);
    check(std::size_t{4096});
    check(std::string{});
    check(std::string(300, 'x'));
    check(SmallRecord{-1, 1e300, false});
    check(Catalogue{.head = {"h", {1, 2}}, .entries = {{"e", {-5}}}});
    check(Assorted{
        .tagged = {9, "nine"},
        .tint   = Tint::Red,
        .flags  = {0},
        .big    = 77,
        .triple = {7, 8, 9},
        .wide   = u"uv",
        .letter = 'q',
        .small  = -128,
        .ratio  = -0.5F});
}

TEST_CASE("reflection codec round-trips values Alpaca cannot") {
    // Alpaca's decoder stops after sizeof(T) varint bytes, so these never survived a round trip
    // (the Alpaca path reports "size mismatch"); the encoding itself is unchanged.
    CHECK(alpacaPayload(int32_t{1} << 30) == reflectionPayload(int32_t{1} << 30));
    CHECK(roundTrip(int32_t{1} << 30) == int32_t{1} << 30);
    CHECK(roundTrip(std::numeric_limits<int32_t>::max()) == std::numeric_limits<int32_t>::max());
    CHECK(roundTrip(std::numeric_limits<int32_t>::min()) == std::numeric_limits<int32_t>::min());
    CHECK(roundTrip(std::numeric_limits<int64_t>::min()) == std::numeric_limits<int64_t>::min());
    CHECK(roundTrip(std::numeric_limits<uint32_t>::max()) == std::numeric_limits<uint32_t>::max());
    CHECK(roundTrip(std::numeric_limits<uint64_t>::max()) == std::numeric_limits<uint64_t>::max());

    CHECK(alpacaPayload(OptionalFirst{.maybe = 5, .after = 6}).empty());
    CHECK(roundTrip(OptionalFirst{.maybe = 5, .after = 6}) == OptionalFirst{.maybe = 5, .after = 6});
}

TEST_CASE("reflection decoder rejects malformed payloads") {
    auto failsWith = [](auto decoded, std::string_view fragment) {
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error().code == Error::Code::UnserializableType);
        REQUIRE(decoded.error().message.has_value());
        CHECK(decoded.error().message->find(fragment) != std::string::npos);
    };
    failsWith(reflectionDecode<SmallRecord>({0x2A, 0x00}), "shorter");
    failsWith(reflectionDecode<int32_t>({0x05, 0x00}), "size mismatch");
    failsWith(reflectionDecode<bool>({0x02}), "not a valid encoding");
    failsWith(reflectionDecode<uint32_t>({0x85, 0x00}), "not a valid encoding");       // overlong varint
    failsWith(reflectionDecode<uint32_t>({0xFF, 0xFF, 0xFF, 0xFF, 0x7F}), "not a valid encoding"); // > 32 bits
    failsWith(reflectionDecode<int32_t>({0x45, 0x05}), "not a valid encoding");        // needless continuation
    failsWith(reflectionDecode<int32_t>({0x80}), "not a valid encoding");              // negative zero
    failsWith(reflectionDecode<std::string>({0x7F, 0x61}), "shorter");                 // length past the end
    failsWith(reflectionDecode<std::vector<int32_t>>({0xFF, 0xFF, 0x03}), "shorter");

    // Framing errors are codec-independent.
    SlidingBuffer truncatedFrame = framed({0x01, 0x02});
    truncatedFrame.truncateRaw(truncatedFrame.rawSize() - 1);
    auto frameResult = deserialize<int32_t>(truncatedFrame);
    REQUIRE_FALSE(frameResult.has_value());
    CHECK(frameResult.error().code == Error::Code::MalformedInput);
}

TEST_CASE("PreferAlpacaCodec keeps a type on Alpaca with the same bytes") {
    SlidingBuffer buffer;
    REQUIRE_FALSE(serialize(PinnedToAlpaca{.value = -70}, buffer).has_value());
    CHECK(payloadOf(buffer) == std::vector<uint8_t>{0xC6, 0x46});
    auto decoded = deserialize<PinnedToAlpaca>(buffer);
    REQUIRE(decoded.has_value());
    CHECK(decoded->value == -70);
}

#else

static_assert(!UsesReflectionCodec<int32_t>);
static_assert(!UsesReflectionCodec<Catalogue>);

#endif

TEST_SUITE_END();
