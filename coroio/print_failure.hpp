#pragma once

#include <cstdio>
#include <cstdlib>
#include <exception>

namespace NNet {

namespace NDetail {

// Prints "<who>: <where> threw: <what>" for `error`
inline void PrintFailure(const char* who, const char* where, std::exception_ptr error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& ex) {
        // Threads may report at once: one fprintf each, as operator<< on one std::cerr from two
        // threads is a data race in libc++ (TSan)
        std::fprintf(stderr, "%s: %s threw: %s\n", who, where, ex.what());
    } catch (...) {
        std::fprintf(stderr, "%s: %s threw\n", who, where);
    }
}

// PrintFailure, then ends the process: for a failure that nothing can go on after
[[noreturn]] inline void PrintFailureAndAbort(const char* who, const char* where, std::exception_ptr error) noexcept {
    PrintFailure(who, where, error);
    std::abort();
}

} // namespace NDetail

} // namespace NNet
