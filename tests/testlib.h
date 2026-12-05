#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string>

#include <gtest/gtest.h>

template<typename TFn>
void RegisterTest(const char* suite, const char* name, TFn fn) {
    class TFnTest : public testing::Test {
    public:
        explicit TFnTest(TFn fn)
            : Fn(std::move(fn))
        { }

        void TestBody() override {
            Fn();
        }

    private:
        TFn Fn;
    };

    testing::RegisterTest(suite, name, nullptr, nullptr, __FILE__, __LINE__, [fn]() -> testing::Test* {
        return new TFnTest(fn);
    });
}

#define ADD_TEST(f, n, ...) f(n, ##__VA_ARGS__)

#define unit_test(f) RegisterTest(TEST_SUITE_NAME, #f, f)

// For the blobs of Near objects that the tests send
struct TAllocator {
    void* Acquire(size_t size) {
        return ::operator new(size);
    }

    void Release(void* ptr) {
        ::operator delete(ptr);
    }
};

// An output stream like the buffer of a node: Acquire reserves, Commit publishes. `Data` holds the
// committed bytes, and after them a reservation that was not committed.
struct TVectorStream {
    std::string Data;
    size_t Committed = 0;

    std::span<char> Acquire(size_t size) {
        if (Data.size() < Committed + size) {
            Data.resize(Committed + size);
        }
        return {Data.data() + Committed, size};
    }

    void Commit(size_t size) {
        Committed += size;
    }

    uint64_t Offset() const {
        return Committed;
    }
};
