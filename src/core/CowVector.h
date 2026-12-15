#pragma once

#include "core/UninitVector.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>

namespace lila
{
/**
 * An UninitVector whose storage two holders can share until one writes. Copying copies, as a vector does; share() is
 * the only way to share, so code that never calls it pays one flag test on each write and nothing else.
 *
 * A write to a shared holder takes its own copy first. Holders read and written on several threads are safe as long as
 * each holder is written by its owner only, as with any vector.
 */
template <class T>
class CowVector
{
public:
    using Vector = UninitVector<T>;
    using value_type = T;
    using size_type = size_t;
    using iterator = typename Vector::iterator;
    using const_iterator = typename Vector::const_iterator;

    CowVector() : mPtr(std::make_shared<Vector>()) {}
    CowVector(const CowVector& other) : mPtr(std::make_shared<Vector>(*other.mPtr)) {}
    CowVector(CowVector&& other) noexcept : mPtr(std::move(other.mPtr)), mUnique(other.mUnique.load(std::memory_order_acquire))
    {
        other.mPtr = std::make_shared<Vector>();
        other.mUnique.store(true, std::memory_order_release);
    }
    CowVector(Vector&& v) : mPtr(std::make_shared<Vector>(std::move(v))) {}

    CowVector& operator=(const CowVector& other)
    {
        if (this != &other)
        {
            mPtr = std::make_shared<Vector>(*other.mPtr);
            mUnique.store(true, std::memory_order_release);
        }
        return *this;
    }
    CowVector& operator=(CowVector&& other) noexcept
    {
        if (this != &other)
        {
            mPtr = std::move(other.mPtr);
            mUnique.store(other.mUnique.load(std::memory_order_acquire), std::memory_order_release);
            other.mPtr = std::make_shared<Vector>();
            other.mUnique.store(true, std::memory_order_release);
        }
        return *this;
    }
    CowVector& operator=(Vector&& v)
    {
        mPtr = std::make_shared<Vector>(std::move(v));
        mUnique.store(true, std::memory_order_release);
        return *this;
    }

    /** Becomes a holder of other's storage; whichever of the two writes first copies it. */
    void share(const CowVector& other)
    {
        mPtr = other.mPtr;
        mUnique.store(false, std::memory_order_release);
        other.mUnique.store(false, std::memory_order_release);
    }

    size_t size() const { return mPtr->size(); }
    bool empty() const { return mPtr->empty(); }
    size_t capacity() const { return mPtr->capacity(); }
    const T* data() const { return mPtr->data(); }
    T* data() { return own().data(); }
    const T& operator[](size_t i) const { return (*mPtr)[i]; }
    T& operator[](size_t i) { return own()[i]; }
    const T& back() const { return mPtr->back(); }
    T& back() { return own().back(); }
    const_iterator begin() const { return mPtr->begin(); }
    const_iterator end() const { return mPtr->end(); }
    iterator begin() { return own().begin(); }
    iterator end() { return own().end(); }

    void resize(size_t n) { own().resize(n); }
    void resize(size_t n, const T& v) { own().resize(n, v); }
    void reserve(size_t n) { own().reserve(n); }
    void clear() { own().clear(); }
    void shrink_to_fit() { own().shrink_to_fit(); }
    void push_back(const T& v) { own().push_back(v); }
    template <class... A> T& emplace_back(A&&... a) { return own().emplace_back(std::forward<A>(a)...); }
    void assign(size_t n, const T& v) { own().assign(n, v); }

    operator std::span<const T>() const { return {mPtr->data(), mPtr->size()}; }
    operator std::span<T>() { return {own().data(), mPtr->size()}; }

    /** Bytes of storage, and whether another holder shares them. */
    size_t bytes() const { return mPtr->capacity() * sizeof(T); }
    bool shared() const { return mPtr.use_count() > 1; }
    /** The same for every holder sharing the storage. */
    const void* storage() const { return mPtr.get(); }

private:
    Vector& own()
    {
        if (!mUnique.load(std::memory_order_acquire))
            detach();
        return *mPtr;
    }

    void detach()
    {
        static std::array<std::mutex, 64> locks;
        std::lock_guard lock(locks[(reinterpret_cast<uintptr_t>(this) >> 4) % locks.size()]);
        if (mUnique.load(std::memory_order_acquire))
            return;
        if (mPtr.use_count() > 1)
            mPtr = std::make_shared<Vector>(*mPtr);
        mUnique.store(true, std::memory_order_release);
    }

    std::shared_ptr<Vector> mPtr;
    mutable std::atomic<bool> mUnique{true};
};
} // namespace lila
