// Micro-benchmark for the generic-lane value codecs (type/serialization.hpp).
//
// Times encode (SP::serialize into a reused SlidingBuffer) and decode (SP::deserialize of the
// framed value) per representative type. In a reflection build
// (PATHSPACE_REFLECTION_SERIALIZATION=ON) it also times the Alpaca codec on the same values in the
// same binary, so the two codecs are compared under one compiler and one set of flags.
//
// Usage: PathSpaceSerializationBench [--iterations N] [--runs R]
// Reports the median over R runs of the mean ns/op over N operations.

#include "type/SlidingBuffer.hpp"
#include "type/serialization.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct SmallRecord {
    int32_t id{0};
    double  weight{0.0};
    bool    active{false};
};

struct Labelled {
    std::string          name;
    std::vector<int32_t> samples;
};

struct Catalogue {
    Labelled              head;
    std::vector<Labelled> entries;
};

struct BenchOptions {
    std::size_t iterations = 200000;
    int         runs       = 7;
};

// Keeps the optimizer from discarding results.
volatile std::size_t sink = 0;

template <typename Fn>
auto medianNsPerOp(BenchOptions const& options, Fn&& operation) -> double {
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(options.runs));
    for (int run = 0; run < options.runs; ++run) {
        auto const start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < options.iterations; ++i) {
            operation();
        }
        std::chrono::duration<double, std::nano> const elapsed = std::chrono::steady_clock::now() - start;
        samples.push_back(elapsed.count() / static_cast<double>(options.iterations));
    }
    std::ranges::sort(samples);
    return samples[samples.size() / 2];
}

enum class Codec : uint8_t { Selected, Alpaca };

template <typename T>
auto encodeWith(Codec codec, T const& value, SP::SlidingBuffer& buffer) -> void {
    switch (codec) {
    case Codec::Selected:
        (void)SP::serialize(value, buffer);
        return;
    case Codec::Alpaca: {
        // Same framing as SP::serialize, Alpaca payload.
        SP::Header header{};
        auto const start = buffer.rawSize();
        buffer.append(reinterpret_cast<uint8_t const*>(&header), sizeof(header));
        (void)SP::alpaca_codec::encodePayload(value, buffer);
        header.size = static_cast<uint32_t>(buffer.rawSize() - start - sizeof(header));
        std::memcpy(buffer.rawDataMutable().data() + start, &header, sizeof(header));
        return;
    }
    }
}

template <typename T>
auto decodeWith(Codec codec, SP::SlidingBuffer const& buffer) -> std::size_t {
    switch (codec) {
    case Codec::Selected:
        return SP::deserialize<T>(buffer).has_value() ? 1U : 0U;
    case Codec::Alpaca: {
        SP::Header header{};
        std::memcpy(&header, buffer.data(), sizeof(header));
        std::span<uint8_t const> payload{buffer.data() + sizeof(header), header.size};
        return SP::alpaca_codec::decodePayload<T>(payload).has_value() ? 1U : 0U;
    }
    }
    return 0U;
}

template <typename T>
auto benchType(BenchOptions const& options, std::string_view name, T const& value, Codec codec) -> void {
    SP::SlidingBuffer buffer;
    encodeWith(codec, value, buffer);
    auto const bytes = buffer.size() - sizeof(SP::Header);
    if (decodeWith<T>(codec, buffer) != 1U) {
        std::fprintf(stderr, "decode failed for %.*s\n", static_cast<int>(name.size()), name.data());
        std::exit(1);
    }

    SP::SlidingBuffer scratch;
    double const encodeNs = medianNsPerOp(options, [&] {
        scratch.truncateRaw(0);
        encodeWith(codec, value, scratch);
        sink = sink + scratch.rawSize();
    });
    double const decodeNs = medianNsPerOp(options, [&] { sink = sink + decodeWith<T>(codec, buffer); });

    char const* codecName = "alpaca";
    if (codec == Codec::Selected && SP::UsesReflectionCodec<T>) {
        codecName = "reflection";
    }
    std::printf("%-14.*s %-11s %6zu %12.1f %12.1f\n", static_cast<int>(name.size()), name.data(), codecName,
                bytes, encodeNs, decodeNs);
}

template <typename T>
auto benchBoth(BenchOptions const& options, std::string_view name, T const& value) -> void {
    benchType(options, name, value, Codec::Selected);
    if constexpr (SP::UsesReflectionCodec<T>) {
        benchType(options, name, value, Codec::Alpaca);
    }
}

auto parseOptions(int argc, char** argv) -> std::optional<BenchOptions> {
    BenchOptions options;
    for (int i = 1; i < argc; ++i) {
        std::string_view const arg{argv[i]};
        if ((arg == "--iterations" || arg == "--runs") && i + 1 < argc) {
            auto const parsed = std::strtoull(argv[++i], nullptr, 10);
            if (parsed == 0) {
                return std::nullopt;
            }
            if (arg == "--iterations") {
                options.iterations = parsed;
            } else {
                options.runs = static_cast<int>(parsed);
            }
        } else {
            return std::nullopt;
        }
    }
    return options;
}

} // namespace

auto main(int argc, char** argv) -> int {
    auto const options = parseOptions(argc, argv);
    if (!options) {
        std::fprintf(stderr, "usage: %s [--iterations N] [--runs R]\n", argv[0]);
        return 2;
    }

    std::printf("reflection codec compiled in: %s\n", PATHSPACE_HAS_REFLECTION_CODEC ? "yes" : "no");
    std::printf("%-14s %-11s %6s %12s %12s\n", "type", "codec", "bytes", "encode ns", "decode ns");

    benchBoth(*options, "int32", int32_t{-123456});
    benchBoth(*options, "SmallRecord", SmallRecord{42, 3.5, true});
    benchBoth(*options, "string(64)", std::string(64, 'p'));

    Catalogue catalogue{.head = {"catalogue", {1, 2, 3, 4}}, .entries = {}};
    for (int i = 0; i < 16; ++i) {
        catalogue.entries.push_back(Labelled{"entry-" + std::to_string(i), std::vector<int32_t>(8, i * 1000)});
    }
    benchBoth(*options, "Catalogue", catalogue);
    return sink == 0 ? 1 : 0;
}
