#pragma once

#include "core/Error.hpp"
#include "type/InputMetadata.hpp"
#include "type/InputMetadataT.hpp"
#include "core/TestAccess.hpp"

#include <atomic>
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <span>
#include <typeinfo>
#include <thread>

namespace SP {

namespace testing {
using PodPayloadPushHook = void (*)();
inline std::atomic<PodPayloadPushHook>& podPayloadPushHook() {
    static std::atomic<PodPayloadPushHook> hook{nullptr};
    return hook;
}
inline void SetPodPayloadPushHook(PodPayloadPushHook hook) {
    podPayloadPushHook().store(hook, std::memory_order_relaxed);
}
inline PodPayloadPushHook GetPodPayloadPushHook() {
    return podPayloadPushHook().load(std::memory_order_relaxed);
}
} // namespace testing

// Type-erased base so Node can hold any POD payload.
struct PodPayloadBase {
    virtual ~PodPayloadBase()                                    = default;
    [[nodiscard]] virtual std::type_info const& type() const noexcept                                                      = 0;
    [[nodiscard]] virtual bool                  matches(std::type_info const& ti) const noexcept                           = 0;
    [[nodiscard]] virtual std::size_t           size() const noexcept                                                      = 0;
    [[nodiscard]] virtual std::size_t           elementSize() const noexcept                                               = 0;
    [[nodiscard]] virtual std::size_t           headIndex() const noexcept                                                 = 0;
    [[nodiscard]] virtual std::size_t           publishedTail() const noexcept                                             = 0;
    [[nodiscard]] virtual InputMetadata const&  podMetadata() const noexcept                                               = 0;
    virtual bool                  pushValue(void const* value)   = 0;
    virtual std::optional<Error>  readTo(void* out) const        = 0;
    virtual std::optional<Error>  takeTo(void* out)              = 0;
    virtual std::optional<Error>  withSpanRaw(std::function<void(void const*, std::size_t)> const& fn) const = 0;
    virtual std::optional<Error>  withSpanMutableRaw(std::function<void(void*, std::size_t)> const& fn)      = 0;
    // Pinned variants keep the underlying buffer alive for the caller by passing a shared_ptr token.
    virtual std::optional<Error>  withSpanRawPinned(std::function<void(void const*, std::size_t, std::shared_ptr<void> const&)> const& fn) const {
        return withSpanRaw([&](void const* data, std::size_t count) { fn(data, count, {}); });
    }
    virtual std::optional<Error>  withSpanMutableRawPinned(std::function<void(void*, std::size_t, std::shared_ptr<void> const&)> const& fn) {
        return withSpanMutableRaw([&](void* data, std::size_t count) { fn(data, count, {}); });
    }
    virtual std::optional<Error>  withSpanRawFrom(std::size_t startIndex,
                                                  std::function<void(void const*, std::size_t)> const& fn) const = 0;
    virtual std::optional<Error>  withSpanMutableRawFrom(std::size_t startIndex,
                                                         std::function<void(void*, std::size_t)> const& fn)      = 0;
    virtual std::optional<Error>  withSpanRawFromPinned(std::size_t startIndex,
                                                        std::function<void(void const*, std::size_t, std::shared_ptr<void> const&)> const& fn) const {
        return withSpanRawFrom(startIndex, [&](void const* data, std::size_t count) { fn(data, count, {}); });
    }
    virtual std::optional<Error>  withSpanMutableRawFromPinned(std::size_t startIndex,
                                                               std::function<void(void*, std::size_t, std::shared_ptr<void> const&)> const& fn) {
        return withSpanMutableRawFrom(startIndex, [&](void* data, std::size_t count) { fn(data, count, {}); });
    }
    virtual std::optional<Error>  popCount(std::size_t count) = 0;
    virtual bool                  freezeForUpgrade()             = 0;
    // Undo freezeForUpgrade() when the upgrade could not go ahead (it failed to allocate before
    // taking any element), so the lane accepts pushes again.
    virtual void                  thawAfterFailedUpgrade() noexcept {}
    struct Reservation {
        void*        ptr   = nullptr;
        std::size_t  index = 0;
    };
    struct ReservationSpan {
        void*        ptr   = nullptr;
        std::size_t  index = 0;
        std::size_t  count = 0;
    };
    virtual std::optional<Reservation> reserveOne()                      = 0;
    virtual void                       publishOne(std::size_t index)     = 0;
    virtual void                       rollbackOne(std::size_t index)    = 0;
    virtual std::optional<ReservationSpan> reserveSpan(std::size_t count) = 0;
    virtual void                         publishSpan(std::size_t index, std::size_t count) = 0;
    virtual void                         rollbackSpan(std::size_t index, std::size_t count) = 0;
    [[nodiscard]] virtual std::optional<std::size_t> packSpanStart() const noexcept                                         = 0;
    virtual void                       markPackSpanStart(std::size_t startIndex) noexcept                     = 0;
};

// Lock-free single-lane queue of trivially copyable values.
//
// Concurrency contract:
//  - push/reserve/publish may run concurrently with every other operation; they only write slots
//    beyond the published tail.
//  - take/read/const spans may run concurrently with each other.
//  - A mutable span (withSpanMutable*, including the spans handed out by spanPackMut) grants
//    exclusive write access to the elements it covers. Callers must not run take, read, a const
//    span or another mutable span on the same lane while such an edit is in progress; the element
//    values would be a data race. Queue structure and element counts stay consistent regardless.
//    Serializing this inside the payload is not possible: pack operations hand raw pointers to the
//    caller after leaving the payload, so exclusion has to come from the caller.
//  - Debug builds (NDEBUG undefined) assert on the single-lane violations they can observe.
template <typename T>
class PodPayload final : public PodPayloadBase {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

public:
    // The lane's element buffers (and their shared_ptr control blocks) allocate from `resource`,
    // which must not be null and must outlive the payload and every span pinned from it.
    explicit PodPayload(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : resource_(resource), buffer_(makeBuffer(resource, InitialCapacity)) {}

    std::type_info const& type() const noexcept override { return typeid(T); }
    bool matches(std::type_info const& ti) const noexcept override { return ti == typeid(T); }
    std::size_t elementSize() const noexcept override { return sizeof(T); }
    std::size_t headIndex() const noexcept override { return head_.load(std::memory_order_acquire); }
    std::size_t publishedTail() const noexcept override { return publishedTail_.load(std::memory_order_acquire); }
    std::size_t size() const noexcept override {
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        return tail >= head ? tail - head : 0;
    }

    // The payload, its control block and its buffers live on `resource`.
    static std::shared_ptr<PodPayloadBase> CreateShared(std::pmr::memory_resource* resource) {
        return std::allocate_shared<PodPayload<T>>(std::pmr::polymorphic_allocator<PodPayload<T>>{resource}, resource);
    }

    static InputMetadata const& StaticMetadata() {
        static InputMetadata meta{InputMetadataT<T>{}};
        if (meta.createPodPayload == nullptr) {
            meta.createPodPayload = &PodPayload<T>::CreateShared;
        }
        return meta;
    }

    // Push value; returns true on success.
    bool push(T const& value) {
        if (frozen_.load(std::memory_order_acquire)) {
            return false;
        }
        for (;;) {
            auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
            auto tail = tail_.load(std::memory_order_acquire);
            if (tail < buf->capacity) {
                if (tail_.compare_exchange_weak(tail, tail + 1, std::memory_order_acq_rel)) {
                    if (auto hook = testing::GetPodPayloadPushHook()) {
                        hook();
                    }
                    buf->data[tail] = value;
                    publishTail(tail + 1);
                    return true;
                }
                continue;
            }
            ensureCapacity(tail + 1);
        }
    }

    // Peek front without popping.
    std::optional<Error> read(T* out) const {
        assertNoActiveEdit();
        for (;;) {
            auto head = head_.load(std::memory_order_acquire);
            auto tail = publishedTail_.load(std::memory_order_acquire);
            if (head >= tail) {
                return Error{Error::Code::NoObjectFound, "No data available"};
            }
            auto buf = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
            if (head < buf->capacity) {
                *out = buf->data[head];
                return std::nullopt;
            }
            // Should not happen; try to help forward progress.
            return Error{Error::Code::UnknownError, "PodPayload buffer bounds error"};
        }
    }

    // Pop front.
    std::optional<Error> take(T* out) {
        assertNoActiveEdit();
        for (;;) {
            auto head = head_.load(std::memory_order_acquire);
            auto tail = publishedTail_.load(std::memory_order_acquire);
            if (head >= tail) {
                return Error{Error::Code::NoObjectFound, "No data available"};
            }
            if (!head_.compare_exchange_weak(head, head + 1, std::memory_order_acq_rel)) {
                continue;
            }
            auto buf = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
            if (head < buf->capacity) {
                *out = buf->data[head];
                return std::nullopt;
            }
            return Error{Error::Code::UnknownError, "PodPayload buffer bounds error"};
        }
    }

    std::optional<Error> popCount(std::size_t count) override {
        if (count == 0) {
            return std::nullopt;
        }
        for (;;) {
            auto head = head_.load(std::memory_order_acquire);
            auto tail = publishedTail_.load(std::memory_order_acquire);
            if (head + count > tail) {
                return Error{Error::Code::NoObjectFound, "Pop exceeds available elements"};
            }
            if (head_.compare_exchange_weak(head, head + count, std::memory_order_acq_rel)) {
                auto marker = packSpanStart_.load(std::memory_order_acquire);
                if (marker != NoPackSpanStart && marker < head + count) {
                    packSpanStart_.compare_exchange_strong(marker, head + count, std::memory_order_release, std::memory_order_relaxed);
                }
                return std::nullopt;
            }
        }
    }

    // Invoke callback with a snapshot span of current queue (head..tail).
    template <typename Fn>
    std::optional<Error> withSpan(Fn&& fn) const {
        assertNoActiveEdit();
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        std::span<const T> sp;
        if (tail > head) {
            sp = std::span<const T>(buf->data + head, tail - head);
        }
        fn(sp);
        return std::nullopt;
    }

    // Invoke callback with a mutable view of the current queue (head..tail). Caller may edit in place.
    template <typename Fn>
    std::optional<Error> withSpanMutable(Fn&& fn) {
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        std::span<T> sp;
        if (tail > head) {
            sp = std::span<T>(buf->data + head, tail - head);
        }
        {
            EditScope edit(*this);
            fn(sp);
        }
        return std::nullopt;
    }

    bool pushValue(void const* value) override {
        auto typed = static_cast<T const*>(value);
        if (!typed) return false;
        return push(*typed);
    }

    std::optional<Error> readTo(void* out) const override {
        return read(static_cast<T*>(out));
    }

    std::optional<Error> takeTo(void* out) override {
        return take(static_cast<T*>(out));
    }

    std::optional<Error> withSpanRaw(std::function<void(void const*, std::size_t)> const& fn) const override {
        return withSpan([&](std::span<const T> sp) { fn(static_cast<void const*>(sp.data()), sp.size()); });
    }

    std::optional<Error> withSpanMutableRaw(std::function<void(void*, std::size_t)> const& fn) override {
        return withSpanMutable([&](std::span<T> sp) { fn(static_cast<void*>(sp.data()), sp.size()); });
    }

    std::optional<Error> withSpanRawPinned(std::function<void(void const*, std::size_t, std::shared_ptr<void> const&)> const& fn) const override {
        assertNoActiveEdit();
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        std::span<const T> sp;
        if (tail > head) {
            sp = std::span<const T>(buf->data + head, tail - head);
        }
        fn(static_cast<void const*>(sp.data()), sp.size(), std::static_pointer_cast<void>(buf));
        return std::nullopt;
    }

    std::optional<Error> withSpanMutableRawPinned(std::function<void(void*, std::size_t, std::shared_ptr<void> const&)> const& fn) override {
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        std::span<T> sp;
        if (tail > head) {
            sp = std::span<T>(buf->data + head, tail - head);
        }
        {
            EditScope edit(*this);
            fn(static_cast<void*>(sp.data()), sp.size(), std::static_pointer_cast<void>(buf));
        }
        return std::nullopt;
    }

    std::optional<Error> withSpanRawFrom(std::size_t startIndex,
                                         std::function<void(void const*, std::size_t)> const& fn) const override {
        assertNoActiveEdit();
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        auto start = std::max(head, startIndex);
        std::span<const T> sp;
        if (tail > start) {
            sp = std::span<const T>(buf->data + start, tail - start);
        }
        fn(static_cast<void const*>(sp.data()), sp.size());
        return std::nullopt;
    }

    std::optional<Error> withSpanMutableRawFrom(std::size_t startIndex,
                                                std::function<void(void*, std::size_t)> const& fn) override {
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        auto start = std::max(head, startIndex);
        std::span<T> sp;
        if (tail > start) {
            sp = std::span<T>(buf->data + start, tail - start);
        }
        {
            EditScope edit(*this);
            fn(static_cast<void*>(sp.data()), sp.size());
        }
        return std::nullopt;
    }

    std::optional<Error> withSpanRawFromPinned(std::size_t startIndex,
                                               std::function<void(void const*, std::size_t, std::shared_ptr<void> const&)> const& fn) const override {
        assertNoActiveEdit();
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        auto start = std::max(head, startIndex);
        std::span<const T> sp;
        if (tail > start) {
            sp = std::span<const T>(buf->data + start, tail - start);
        }
        fn(static_cast<void const*>(sp.data()), sp.size(), std::static_pointer_cast<void>(buf));
        return std::nullopt;
    }

    std::optional<Error> withSpanMutableRawFromPinned(std::size_t startIndex,
                                                      std::function<void(void*, std::size_t, std::shared_ptr<void> const&)> const& fn) override {
        auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        auto head = head_.load(std::memory_order_acquire);
        auto tail = publishedTail_.load(std::memory_order_acquire);
        if (head > tail) {
            return Error{Error::Code::UnknownError, "PodPayload corrupted indices"};
        }
        auto start = std::max(head, startIndex);
        std::span<T> sp;
        if (tail > start) {
            sp = std::span<T>(buf->data + start, tail - start);
        }
        {
            EditScope edit(*this);
            fn(static_cast<void*>(sp.data()), sp.size(), std::static_pointer_cast<void>(buf));
        }
        return std::nullopt;
    }

    // Marks an in-place mutable span edit for the duration of its callback (contract checking).
    struct EditScope {
        explicit EditScope(PodPayload const& owner) noexcept : owner_(owner) {
            owner_.mutableEditors_.fetch_add(1, std::memory_order_acq_rel);
        }
        ~EditScope() { owner_.mutableEditors_.fetch_sub(1, std::memory_order_acq_rel); }
        EditScope(EditScope const&)            = delete;
        EditScope& operator=(EditScope const&) = delete;

    private:
        PodPayload const& owner_;
    };

    void assertNoActiveEdit() const noexcept {
        assert(mutableEditors_.load(std::memory_order_acquire) == 0
               && "PodPayload: element access concurrent with an in-place mutable span edit");
    }

    InputMetadata const& podMetadata() const noexcept override { return StaticMetadata(); }

    bool freezeForUpgrade() override { return freezeForUpgradeImpl(); }
    void thawAfterFailedUpgrade() noexcept override { frozen_.store(false, std::memory_order_release); }

    std::optional<Reservation> reserveOne() override {
        if (frozen_.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        for (;;) {
            auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
            auto tail = tail_.load(std::memory_order_acquire);
            if (tail < buf->capacity) {
                if (tail_.compare_exchange_weak(tail, tail + 1, std::memory_order_acq_rel)) {
                    return Reservation{static_cast<void*>(buf->data + tail), tail};
                }
                continue;
            }
            ensureCapacity(tail + 1);
        }
    }

    std::optional<ReservationSpan> reserveSpan(std::size_t count) override {
        if (frozen_.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        for (;;) {
            auto buf  = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
            auto tail = tail_.load(std::memory_order_acquire);
            if (tail + count <= buf->capacity) {
                if (tail_.compare_exchange_weak(tail, tail + count, std::memory_order_acq_rel)) {
                    return ReservationSpan{static_cast<void*>(buf->data + tail), tail, count};
                }
                continue;
            }
            ensureCapacity(tail + count);
        }
    }

    void publishOne(std::size_t index) override {
        auto desired = index + 1;
        auto current = publishedTail_.load(std::memory_order_acquire);
        while (current < desired
               && !publishedTail_.compare_exchange_weak(current, desired, std::memory_order_release, std::memory_order_relaxed)) {
            // current updated by compare_exchange_weak; loop until we advance or observe newer publish
        }
    }

    void publishSpan(std::size_t index, std::size_t count) override {
        if (count == 0) return;
        auto desired = index + count;
        auto current = publishedTail_.load(std::memory_order_acquire);
        while (current < desired
               && !publishedTail_.compare_exchange_weak(current, desired, std::memory_order_release, std::memory_order_relaxed)) {
            // current updated by compare_exchange_weak; loop until we advance or observe newer publish
        }
    }

    void rollbackOne(std::size_t index) override {
        auto expected = index + 1;
        tail_.compare_exchange_strong(expected, index, std::memory_order_acq_rel);
    }

    void rollbackSpan(std::size_t index, std::size_t count) override {
        auto expected = index + count;
        tail_.compare_exchange_strong(expected, index, std::memory_order_acq_rel);
    }

    std::optional<std::size_t> packSpanStart() const noexcept override {
        auto start = packSpanStart_.load(std::memory_order_acquire);
        if (start == NoPackSpanStart) {
            return std::nullopt;
        }
        return start;
    }

    void markPackSpanStart(std::size_t startIndex) noexcept override {
        auto current = packSpanStart_.load(std::memory_order_acquire);
        while (current == NoPackSpanStart || current < startIndex) {
            if (packSpanStart_.compare_exchange_weak(current, startIndex, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    // Prevent further pushes when migrating to NodeData.
    bool freezeForUpgradeImpl() {
        bool expected = false;
        if (!frozen_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return false;
        }
        waitForPublish();
        return true;
    }

    [[nodiscard]] auto empty() const noexcept -> bool {
        return head_.load(std::memory_order_acquire) >= publishedTail_.load(std::memory_order_acquire);
    }

private:
    // Element storage of one capacity generation, on the payload's resource. Readers pin it through
    // the shared_ptr, so a retired buffer is freed when the last reader lets go, from whichever
    // thread that is.
    struct Buffer {
        // Elements are value-initialized, as std::make_unique<T[]> did.
        Buffer(std::pmr::memory_resource* resourceIn, std::size_t cap)
            : capacity(cap), data(allocateArray(resourceIn, cap)), resource(resourceIn) {}
        ~Buffer() {
            std::destroy_n(this->data, this->capacity);
            this->resource->deallocate(this->data, this->capacity * sizeof(T), alignof(T));
        }
        Buffer(Buffer const&)            = delete;
        Buffer& operator=(Buffer const&) = delete;

        std::size_t                capacity;
        T*                         data;
        std::pmr::memory_resource* resource;

    private:
        static auto allocateArray(std::pmr::memory_resource* resource, std::size_t count) -> T* {
            auto* raw = static_cast<T*>(resource->allocate(count * sizeof(T), alignof(T)));
            try {
                std::uninitialized_value_construct_n(raw, count);
            } catch (...) {
                resource->deallocate(raw, count * sizeof(T), alignof(T));
                throw;
            }
            return raw;
        }
    };

    static auto makeBuffer(std::pmr::memory_resource* resource, std::size_t capacity) -> std::shared_ptr<Buffer> {
        return std::allocate_shared<Buffer>(std::pmr::polymorphic_allocator<Buffer>{resource}, resource, capacity);
    }

    mutable std::atomic<std::uint32_t> mutableEditors_{0};
    static constexpr std::size_t InitialCapacity = 1024;
    static constexpr std::size_t NoPackSpanStart = std::numeric_limits<std::size_t>::max();

    void publishTail(std::size_t next) {
        auto expected = next - 1;
        while (!publishedTail_.compare_exchange_weak(expected, next, std::memory_order_release, std::memory_order_relaxed)) {
            expected = next - 1;
        }
    }

    void waitForPublish() const {
        while (publishedTail_.load(std::memory_order_acquire) < tail_.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    void ensureCapacity(std::size_t needed) {
        std::lock_guard<std::mutex> lg(resizeMutex_);
        auto buf = std::atomic_load_explicit(&buffer_, std::memory_order_acquire);
        if (buf->capacity > needed) {
            return;
        }
        std::size_t newCap = buf->capacity * 2;
        if (newCap <= needed)
            newCap = needed + 1;
        auto newBuf = makeBuffer(this->resource_, newCap);
        auto tail   = tail_.load(std::memory_order_acquire);
        auto copyUpTo = std::min(tail, buf->capacity);
        for (std::size_t i = 0; i < copyUpTo; ++i) {
            newBuf->data[i] = buf->data[i];
        }
        std::atomic_store_explicit(&buffer_, newBuf, std::memory_order_release);
    }

    std::pmr::memory_resource*      resource_;
    mutable std::shared_ptr<Buffer> buffer_;
    std::atomic<std::size_t>                     head_{0};
    std::atomic<std::size_t>                     tail_{0};
    std::atomic<std::size_t>                     publishedTail_{0};
    std::atomic<std::size_t>                     packSpanStart_{NoPackSpanStart};
    mutable std::mutex                           resizeMutex_;
    std::atomic<bool>                            frozen_{false};
};

} // namespace SP
