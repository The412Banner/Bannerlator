#pragma once

// Clang thread-safety analysis (-Wthread-safety; tools/build_apk.py turns it on for the whole runtime together with
// _LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS, which makes std::mutex / std::lock_guard / std::unique_lock known to it).
//
// A variable marked MLR_GUARDED_BY(mtx) may only be touched with `mtx` held; a function marked MLR_REQUIRES(mtx) may
// only be called with it held. The compiler then reports every access that cannot be proven to hold the lock, at
// build time, instead of a rare crash on the phone. Unannotated code is not checked, so modules are annotated one
// at a time (docs/optimization-audit-3.md, C5 lists what is covered).
//
// Lambdas are analysed as functions of their own: a predicate passed to std::condition_variable::wait runs with the
// lock held but cannot say so, hence MLR_NO_THREAD_SAFETY_ANALYSIS on such lambdas.

#if defined(__clang__)
#define MLR_TSA(x) __attribute__((x))
#else
#define MLR_TSA(x)
#endif

#define MLR_CAPABILITY(name) MLR_TSA(capability(name))
#define MLR_SCOPED_CAPABILITY MLR_TSA(scoped_lockable)
#define MLR_GUARDED_BY(mtx) MLR_TSA(guarded_by(mtx))
#define MLR_PT_GUARDED_BY(mtx) MLR_TSA(pt_guarded_by(mtx))
#define MLR_REQUIRES(...) MLR_TSA(requires_capability(__VA_ARGS__))
#define MLR_REQUIRES_SHARED(...) MLR_TSA(requires_shared_capability(__VA_ARGS__))
#define MLR_EXCLUDES(...) MLR_TSA(locks_excluded(__VA_ARGS__))
#define MLR_ACQUIRE(...) MLR_TSA(acquire_capability(__VA_ARGS__))
#define MLR_ACQUIRE_SHARED(...) MLR_TSA(acquire_shared_capability(__VA_ARGS__))
#define MLR_RELEASE(...) MLR_TSA(release_capability(__VA_ARGS__))
#define MLR_RELEASE_SHARED(...) MLR_TSA(release_shared_capability(__VA_ARGS__))
#define MLR_NO_THREAD_SAFETY_ANALYSIS MLR_TSA(no_thread_safety_analysis)

#include <mutex>

namespace machlator {

// std::unique_lock the analysis can follow. libc++ annotates std::mutex, std::lock_guard and std::scoped_lock, but
// not std::unique_lock, so guarded variables touched under a unique_lock (every condition-variable wait) would be
// reported as unprotected. Pass std_lock() to std::condition_variable::wait.
class MLR_SCOPED_CAPABILITY UniqueLock {
public:
    explicit UniqueLock(std::mutex& m) MLR_ACQUIRE(m) : lk_(m) {}
    ~UniqueLock() MLR_RELEASE() {}
    UniqueLock(const UniqueLock&) = delete;
    UniqueLock& operator=(const UniqueLock&) = delete;

    void lock() MLR_ACQUIRE() { lk_.lock(); }
    void unlock() MLR_RELEASE() { lk_.unlock(); }
    std::unique_lock<std::mutex>& std_lock() { return lk_; }

private:
    std::unique_lock<std::mutex> lk_;
};

}  // namespace machlator
