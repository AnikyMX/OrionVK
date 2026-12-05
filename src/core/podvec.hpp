#pragma once
// Growable array of trivially copyable T. Capacity is kept across clear(), so a steady state never
// allocates; growth (slow path) doubles. Out of memory aborts (-fno-exceptions).
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "core/log.hpp"

namespace orionvk {

template <class T>
class PodVec {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    PodVec() = default;
    PodVec(const PodVec&) = delete;
    PodVec& operator=(const PodVec&) = delete;
    ~PodVec() { std::free(p_); }

    T* data() { return p_; }
    const T* data() const { return p_; }
    std::uint32_t size() const { return n_; }
    bool empty() const { return n_ == 0; }
    T& operator[](std::uint32_t i) { return p_[i]; }
    const T& operator[](std::uint32_t i) const { return p_[i]; }
    T* begin() { return p_; }
    T* end() { return p_ + n_; }
    const T* begin() const { return p_; }
    const T* end() const { return p_ + n_; }
    T& back() { return p_[n_ - 1]; }
    const T& back() const { return p_[n_ - 1]; }

    void clear() { n_ = 0; }
    void pop_back() { --n_; }
    void reset() {  // clear and release the memory
        std::free(p_);
        p_ = nullptr;
        n_ = cap_ = 0;
    }

    T& push_back(const T& v) {
        if (n_ == cap_) [[unlikely]] grow(n_ + 1);
        p_[n_] = v;
        return p_[n_++];
    }
    // Appends `count` uninitialized elements; returns the first.
    T* append(std::uint32_t count) {
        if (n_ + count > cap_) [[unlikely]] grow(n_ + count);
        T* r = p_ + n_;
        n_ += count;
        return r;
    }
    // Size `count`, new elements zero-filled.
    void resize(std::uint32_t count) {
        if (count > cap_) grow(count);
        if (count > n_) std::memset(static_cast<void*>(p_ + n_), 0, sizeof(T) * (count - n_));
        n_ = count;
    }

private:
    [[gnu::noinline]] void grow(std::uint32_t need) {
        std::uint32_t c = cap_ ? cap_ * 2 : 16;
        while (c < need) c *= 2;
        void* q = std::realloc(p_, sizeof(T) * c);
        if (!q) {
            ORIONVK_LOGF("out of memory (%u elements of %zu bytes)", c, sizeof(T));
            std::abort();
        }
        p_ = static_cast<T*>(q);
        cap_ = c;
    }

    T* p_ = nullptr;
    std::uint32_t n_ = 0, cap_ = 0;
};

}  // namespace orionvk
