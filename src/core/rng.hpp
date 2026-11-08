#pragma once
#include <cstdint>
#include <vector>

namespace hexudon {

// RNG nhanh, seed cố định để tái lập kết quả. xorshift64.
class Rng {
public:
    explicit Rng(uint64_t seed = 0) { reseed(seed); }
    void reseed(uint64_t seed) { state_ = seed ? seed : 0x9e3779b97f4a7c15ULL; }
    uint64_t next() {
        uint64_t x = state_;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        state_ = x;
        return x;
    }
    // Random integer [0, n). Dùng mul-shift 128-bit để tránh bias của %.
    uint64_t nextUint(uint64_t n) {
        if (n <= 1) return 0;
        uint64_t threshold = (~n + 1) % n; // bù trừ bias
        while (true) {
            uint64_t x = next();
            __uint128_t m = (__uint128_t)x * (__uint128_t)n;
            uint64_t lo = (uint64_t)m;
            if (lo >= threshold) return (uint64_t)(m >> 64);
        }
    }
    int range(int lo, int hi) { // [lo, hi]
        return (int)nextUint((uint64_t)(hi - lo + 1)) + lo;
    }
    double nextDouble() { // [0,1)
        return (double)(next() >> 11) * (1.0 / (1ULL << 53));
    }
    template<typename T>
    const T& pick(const std::vector<T>& vec) { return vec[nextUint(vec.size())]; }
    template<typename T>
    T& pick(std::vector<T>& vec) { return vec[nextUint(vec.size())]; }
private:
    uint64_t state_ = 0;
};

} // namespace hexudon
