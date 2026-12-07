# Plan: Reflection-Based Serialization (replacing Alpaca)

Status: **prototype landed, default unchanged (Alpaca)**. Backlog item: "Adopt std::serialization
when available [TECHDEBT]" in `docs/AI_Todo.task`.

## 1. What "std::serialization" actually is

There is no `std::serialization` facility in C++26, and none is in flight for C++29. What WG21 did
adopt (Sofia, June 2025) is **static reflection**, which makes a library serializer for aggregates
straightforward:

| Paper | What it gives a serializer | Feature-test macro |
|---|---|---|
| P2996 Reflection for C++26 | `^^T`, `std::meta::nonstatic_data_members_of`, splices `obj.[:member:]` | `__cpp_impl_reflection`, `__cpp_lib_reflection` |
| P1306 Expansion statements | `template for` over the member list | `__cpp_expansion_statements` |
| P3491 `define_static_array` | turns the `consteval` member vector into something `template for` can walk | (with `<meta>`) |
| P3394 Annotations for reflection | `[[=attr]]` on members, e.g. "skip", "rename", "version since" | `__cpp_impl_reflection >= 202603L` (GCC groups it) |

So "adopting the standard facility" means: replace Alpaca's structured-binding arity tricks with a
small in-tree serializer written against `<meta>`. That is what this plan prototypes.

## 2. Compiler support (checked 2026-12-07)

| Toolchain | Where | P2996 reflection | Notes |
|---|---|---|---|
| Apple clang 21.0.0 (clang-2100.4.1.1) | this machine, GitHub `macos-latest` (macOS 26, Xcode 26.6) | **No** (`-freflection` unknown) | Project default compiler. |
| Homebrew GCC 16.2.0 | this machine (`g++-16`) | **Yes** with `-std=c++26 -freflection` | `__cpp_impl_reflection=202603`, `__cpp_lib_reflection=202603`, `__cpp_expansion_statements=202506`. Builds and passes the whole suite on macOS (libstdc++). |
| GCC 13/14/15 | GitHub `ubuntu-latest` (Ubuntu 26.04, image 20261122) and `macos-latest` (Homebrew gcc-13/14/15, image 20261130) | No | Neither runner image ships GCC 16 yet; Ubuntu 26.04 has a `gcc-16` package in the archive, so `apt-get install g++-16` works. |
| Upstream Clang 22/23 | GitHub `ubuntu-latest` (clang 20-22), Homebrew `llvm` | No | clang.llvm.org `cxx_status`: P2996 "No", P3394 "No", P3491 "No", P1306 "Clang 23 (partial)". |
| Bloomberg clang-p2996 fork | build from source | Yes (`-freflection-latest`) | Explicitly experimental; not a production toolchain. |
| MSVC | - | No public release with P2996 | Not a PathSpace target today. |

Sources: GCC C++ status page (P2996: "16 (requires `-freflection`)"), clang C++ status page,
actions/runner-images READMEs for Ubuntu 26.04 and macOS 26 arm64, local `g++-16 -dM -E` probes.

## 3. What was built

### 3.1 One switch point
`src/pathspace/type/serialization.hpp` is now the only place that picks a codec. It owns the
frame (`SP::Header{uint32_t size}` + payload, unchanged) and dispatches the payload to:

- `type/AlpacaCodec.hpp` — the previous Alpaca code moved verbatim
  (`alpaca_codec::encodePayload` / `decodePayload`), still the default;
- `type/ReflectionCodec.hpp` — the new codec (`reflection_codec::encodePayload` /
  `decodePayload`), compiled in only when `PATHSPACE_REFLECTION_SERIALIZATION` is set.

Everything else (`InputMetadataT`, `NodeData`, undo savefiles, `BoundedPathSpace` eviction) keeps
calling `SP::serialize` / `SP::deserialize` / `SP::deserialize_pop`. Swapping the default is a
change to `serialization.hpp` (and the CMake default), nothing else.

### 3.2 Build option
`-DPATHSPACE_REFLECTION_SERIALIZATION=ON` (default `OFF`):
- raises the project to C++26, adds `-freflection` and the
  `PATHSPACE_REFLECTION_SERIALIZATION=1` definition as PUBLIC usage requirements of `PathSpace`
  (every TU that includes `serialization.hpp` must agree on the codec);
- probes the compiler with `check_cxx_source_compiles` and stops with a clear `FATAL_ERROR` when
  it lacks P2996, instead of silently building the Alpaca path;
- `ReflectionCodec.hpp` additionally `#error`s without `__cpp_impl_reflection`.

```bash
cmake -S . -B build-refl -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc-16 -DCMAKE_CXX_COMPILER=g++-16 -DPATHSPACE_REFLECTION_SERIALIZATION=ON
cmake --build build-refl -j && ctest --test-dir build-refl --output-on-failure
```

### 3.3 Per-type fallback to Alpaca
`SP::UsesReflectionCodec<T>` is true when the reflection codec handles `T` end to end. Supported
(mirroring Alpaca's set): `bool`, `char`/`wchar_t`/`char16_t`/`char32_t`, `int8/16`, `uint8/16`,
`float`, `double` (raw bytes); `int32/64`, `uint32/64`, `size_t` (Alpaca varints, exact type
match as in Alpaca); enums (underlying type); `std::basic_string<C>`; `std::vector` (except
`std::vector<bool>`, which Alpaca cannot encode under libc++), `std::array`, `std::optional`,
`std::pair`; and default-constructible aggregates without bases, bit-fields,
reference or const members, recursively. Anything else (`std::map`, `std::variant`, `std::tuple`,
`std::chrono`, `std::unique_ptr`, ...) goes to Alpaca for the whole value. Because the wire format
is shared (below), the per-value choice never shows up in the bytes.

`SP::PreferAlpacaCodec<T>` (specialize to `true`) forces Alpaca for a type the reflection codec
could handle; needed for types with hand-written `alpaca::serialize/deserialize` specializations,
which the reflection codec would otherwise bypass (the fault-injection types in
`tests/unit/type/test_Serialization.cpp` use it).

### 3.4 Implementation notes
- Encoding streams into the destination `SlidingBuffer` through a 256-byte stack chunk; the frame
  header is reserved first and patched afterwards. No temporary `std::vector`.
- Decoding reads the payload span in place. Alpaca's path copies the payload into a vector,
  decodes, encodes a default `T` to get a minimum size, and re-encodes the result to detect
  trailing bytes; the reflection decoder is strict instead (truncation, trailing bytes,
  overlong varints, out-of-range integers, bool bytes other than 0/1 and negative zero are
  `UnserializableType`), so none of that is needed.
- Members are walked by index (`memberAt<T, I>()` in a pack expansion), not with `template for`
  over `std::define_static_array(nonstatic_data_members_of(...))`. GCC 16.2 merges the static
  arrays of two same-named local classes with identical member names (they mangle alike), so the
  second class would be walked with the first one's members ("invalid use of non-static data
  member"); `tests/unit/type/test_InputMetadata.cpp` hit this. The codec therefore needs only
  P2996, not P1306, and a regression test covers the case.
- Error contract unchanged: framing errors are `MalformedInput`; payload errors are
  `UnserializableType` with "shorter than expected" / "size mismatch" messages as before.

## 4. Wire format and compatibility

**Decision: the reflection codec is byte-for-byte Alpaca-compatible.** The generic payload is
persisted (undo savefiles embed `NodeData::serializeSnapshot` output) and the default build keeps
writing Alpaca, so a reflection build must read what Alpaca wrote and vice versa. The format is
Alpaca `options::none` applied to `SP::Wrapper<T>` — note `serialization.hpp` calls
`alpaca::serialize<Wrapper<T>, 1>`, where `1` is the *field count*, not `options::big_endian`:

- `bool`, chars, 8/16-bit integers, `float`, `double`: raw host-order bytes (little-endian on
  every supported target);
- `uint32/uint64/size_t`: unsigned LEB128;
- `int32/int64`: first byte = sign (bit 7) | continuation (bit 6) | low 6 magnitude bits; if the
  magnitude exceeds 63 the full magnitude follows as unsigned LEB128;
- strings/vectors: `size_t` length varint then elements; `std::array`: elements only;
  `std::optional`: presence `bool` then value; `std::pair`/aggregates: members in order.

`tests/unit/type/test_ReflectionCodec.cpp` pins golden bytes for both builds and, in the reflection
build, compares both encoders and cross-decodes Alpaca output.

Where the two differ, Alpaca was already broken, so no working payload changes meaning:

| Case | Alpaca | Reflection codec |
|---|---|---|
| 32-bit varint ≥ 2^28, `uint32` max, `uint64` ≥ 2^56 | encodes correctly, **decoder stops after `sizeof(T)` bytes**; PathSpace reports "size mismatch" | same bytes, decodes correctly |
| `INT32_MIN` / `INT64_MIN` | negation overflow (UB), writes garbage | encodes magnitude 2^31/2^63 correctly |
| Aggregate whose **first member is `std::optional`** | arity detection returns 0: the value is written as **zero bytes** and reads back as `T{}` (silent data loss) | members encoded; Alpaca cannot read the result (it never could round-trip such a value) |
| Nested aggregates Alpaca's arity probe miscounts | compile error ("only N names provided for structured binding") | supported |

The last two rows mean a reflection build accepts a few types the Alpaca build rejects or mangles;
code that must build both ways should stick to types the Alpaca build handles until the default
flips. The silent data loss for optional-first aggregates is a bug in the *default* build today and
deserves its own backlog item (workaround: do not put `std::optional` first).

## 5. Benchmarks

`PathSpaceSerializationBench` (new, `bench/serialization_bench.cpp`) times `SP::serialize` into a
reused buffer and `SP::deserialize` of one framed value, median of 7 runs × 200k ops. In a
reflection build it also runs the Alpaca codec on the same values in the same binary.

Measured 2026-12-07 on the shared Apple M-series development machine (11 cores, other jobs
running, so treat single-digit-percent differences as noise), Release, `--iterations 200000
--runs 9`; ns per operation, median of runs:

| Type (payload bytes) | Apple clang 21, Alpaca (default build) enc / dec | GCC 16 ON, Alpaca enc / dec | GCC 16 ON, reflection enc / dec | Reflection speed-up (GCC, enc / dec) |
|---|---|---|---|---|
| `int32_t` (4) | 83.5 / 105.2 | 70.9 / 95.1 | 23.0 / 7.4 | 3.1x / 12.9x |
| `SmallRecord{int32, double, bool}` (10) | 118.5 / 214.8 | 111.5 / 208.7 | 22.1 / 5.7 | 5.0x / 36.6x |
| `std::string` of 64 chars (65) | 337.6 / 527.5 | 243.4 / 359.1 | 21.1 / 33.6 | 11.5x / 10.7x |
| `Catalogue` (nested struct + `vector<Labelled{string, vector<int32>}>`, 16 entries) (534) | 1463.2 / 3007.5 | 1375.3 / 2849.1 | 320.3 / 851.1 | 4.3x / 3.3x |

(`int32_t` is shown for the codec only; inside PathSpace fundamentals bypass both codecs.)
Most of the decode gap is Alpaca-path overhead rather than Alpaca's per-field work: the copy of
the payload into a vector, the encode of a default `T` for the minimum-size check, and the full
re-encode for the canonical-size check. The encode gap is the temporary vector plus Alpaca's
per-byte `push_back`.

The hierarchy benchmark (`PathSpaceBench`) only inserts `int`s, which take the POD fast path and
never reach either codec; it is unaffected by this change:

| `PathSpaceBench --runs 10 --scale 1.0`, total ms p50 (3 interleaved runs) | Wide tree | Deep chain | Nested chain | Nested fanout |
|---|---|---|---|---|
| base commit (Alpaca in `serialization.hpp`) | 3.78 / 3.67 / 3.69 | 34.55 / 34.64 / 34.30 | 1.07 / 1.10 / 1.08 | 0.45 / 0.46 / 0.46 |
| this change, default build (option OFF) | 3.69 / 3.76 / 3.77 | 35.15 / 34.83 / 34.83 | 1.09 / 1.07 / 1.08 | 0.46 / 0.46 / 0.46 |

## 6. Migration plan

1. **Done (this change):** single switch point, `PATHSPACE_REFLECTION_SERIALIZATION` option,
   reflection codec with Alpaca fallback per type, wire-format golden tests, micro-benchmark.
2. **CI job for the option** (next): add a matrix entry building with GCC 16 and the option ON
   (`ubuntu-26.04` + `apt-get install g++-16`, or `brew install gcc` on macOS) and running the full
   suite. Until then the ON build is verified manually (see §7).
3. **Widen coverage:** `std::map`/`unordered_map`/`set`, `std::variant`, `std::tuple`,
   `std::chrono::duration`, `std::unique_ptr`, C arrays — each with golden bytes against Alpaca —
   so the fallback is only needed for user specializations.
4. **Flip the default** when the triggers in §8 hold: option default ON where the compiler
   supports reflection, Alpaca still compiled for `PreferAlpacaCodec` types and older compilers.
5. **Retire Alpaca** when every supported compiler has reflection: keep a frozen read-only decoder
   only if some on-disk format still needs it (the shared wire format means none should).
6. Later, independent of Alpaca: P3394 annotations (`[[=sp::skip]]`, `[[=sp::since(2)]]`) for
   schema evolution, which Alpaca never offered.

## 7. Verification done for the prototype
- Apple clang 21, option OFF (default), `-DPATHSPACE_WERROR=ON`: full suite 5-loop, `--tidy`
  (zero findings), `--tsan --test`; `PathSpaceBench` unchanged (§5).
- GCC 16.2, option ON, macOS: full suite 5-loop, including the codec cross-check tests that only
  exist there. (GCC emits pre-existing `-Wshadow`/`-Wmissing-field-initializers` warnings in
  unrelated code; none in the codec files.)
- GCC 16.2, option OFF, macOS: builds.

## 8. Triggers for flipping the default
Flip `PATHSPACE_REFLECTION_SERIALIZATION` to ON by default (Alpaca stays as fallback) when **all**
of these hold:
1. Apple clang (the macOS default compiler and `-Werror` gate) ships P2996 without an
   experimental flag, or the project decides to make GCC its macOS compiler.
2. GitHub `ubuntu-latest` and `macos-latest` images ship a reflection-capable compiler by default
   (today: neither; GCC 16 is installable on Ubuntu 26.04).
3. The ON configuration has run in CI (5-loop + TSan) for at least one release cycle without a
   codec-attributed failure.
4. The reflection codec covers every type the test suite stores through the generic lane, so the
   Alpaca fallback is exercised only by `PreferAlpacaCodec` types.
5. The micro-benchmark shows no regression versus Alpaca for any representative type on the
   flipping compiler.
