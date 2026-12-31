#ifndef PRISM_CODECS_HPP
#define PRISM_CODECS_HPP

#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <functional>
#include <memory>
#include <atomic>
#include <iostream>
#include <omp.h>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "prism_buf.hpp"
#include "prism_gpu.hpp"

extern "C" {
#include "libbsc/libbsc.h"
#include "LzmaEnc.h"
#include "LzmaDec.h"
#include "Alloc.h"
#include "Bcj2.h"
#include "Bra.h"
#include "Lzma2Enc.h"
#include "Lzma2Dec.h"
#include "Ppmd7.h"
}

namespace prism {
namespace codecs {

inline bool g_fast_mode = false;
inline bool g_ultra_mode = false;
inline int g_comp_level = 5;
inline std::atomic<bool> g_emit_progress{false};
inline std::atomic<uint64_t> g_prog_total_bytes{0};
inline std::atomic<uint64_t> g_prog_done_bytes{0};
inline std::atomic<uint64_t> g_prog_comp_bytes{0};
inline std::atomic<bool> g_prog_track_payload{false};
inline thread_local int t_prog_suppress_depth{0};
inline thread_local int g_tl_pool_depth = 0;

struct SuppressProgress {
    SuppressProgress() noexcept { ++t_prog_suppress_depth; }
    ~SuppressProgress() { --t_prog_suppress_depth; }
    SuppressProgress(const SuppressProgress&) = delete;
    SuppressProgress& operator=(const SuppressProgress&) = delete;
};

inline void reset_payload_progress(uint64_t total_bytes) {
    g_prog_done_bytes.store(0, std::memory_order_relaxed);
    g_prog_comp_bytes.store(0, std::memory_order_relaxed);
    g_prog_total_bytes.store(total_bytes, std::memory_order_relaxed);
    g_prog_track_payload.store(total_bytes > 0, std::memory_order_relaxed);
}

struct ChunkBuf {
    std::unique_ptr<uint8_t[]> ptr;
    size_t size = 0;
};

struct BscMemPool {
    struct Entry {
        size_t cap;
        uint8_t* base;
    };
    static constexpr size_t kHdrSize = 64;
    static constexpr size_t kMinCache = 65536;
    static constexpr size_t kMaxEntries = 24;
    static constexpr size_t kMaxBytes = 512ULL << 20;

    std::mutex mtx;
    std::vector<Entry> free_list;
    size_t cached_bytes = 0;

    static BscMemPool& instance() {
        static BscMemPool pool;
        return pool;
    }

    static void* raw_alloc(size_t total) {
#ifdef _WIN32
        return _aligned_malloc(total, 64);
#else
        void* p = nullptr;
        return (posix_memalign(&p, 64, total) == 0) ? p : nullptr;
#endif
    }

    static void raw_free(void* base) {
#ifdef _WIN32
        _aligned_free(base);
#else
        std::free(base);
#endif
    }

    void* alloc(size_t n, bool zero) {
        if (n == 0) n = 1;
        if (n >= kMinCache) {
            uint8_t* reused = nullptr;
            size_t cap = 0;
            {
                std::lock_guard<std::mutex> lk(mtx);
                size_t best_idx = free_list.size();
                size_t best_cap = SIZE_MAX;
                const size_t max_ok = n + (n >> 2);
                for (size_t i = 0; i < free_list.size(); ++i) {
                    size_t c = free_list[i].cap;
                    if (c >= n && c <= max_ok && c < best_cap) {
                        best_cap = c;
                        best_idx = i;
                    }
                }
                if (best_idx < free_list.size()) {
                    reused = free_list[best_idx].base;
                    cap = best_cap;
                    free_list[best_idx] = free_list.back();
                    free_list.pop_back();
                    cached_bytes -= cap;
                }
            }
            if (reused) {
                std::memcpy(reused, &cap, sizeof(cap));
                void* p = reused + kHdrSize;
                if (zero) std::memset(p, 0, n);
                return p;
            }
        }
        if (n > SIZE_MAX - kHdrSize) return nullptr;
        uint8_t* base = static_cast<uint8_t*>(raw_alloc(n + kHdrSize));
        if (!base) return nullptr;
        std::memcpy(base, &n, sizeof(n));
        void* p = base + kHdrSize;
        if (zero) std::memset(p, 0, n);
        return p;
    }

    void dealloc(void* p) {
        if (!p) return;
        uint8_t* base = static_cast<uint8_t*>(p) - kHdrSize;
        size_t cap = 0;
        std::memcpy(&cap, base, sizeof(cap));
        if (cap >= kMinCache && cap <= (256ULL << 20)) {
            std::lock_guard<std::mutex> lk(mtx);
            if (free_list.size() < kMaxEntries && cached_bytes + cap <= kMaxBytes) {
                free_list.push_back(Entry{cap, base});
                cached_bytes += cap;
                return;
            }
        }
        raw_free(base);
    }

    ~BscMemPool() {
        for (const auto& e : free_list) raw_free(e.base);
        free_list.clear();
        cached_bytes = 0;
    }
};

inline void* bsc_pool_malloc(size_t n) { return BscMemPool::instance().alloc(n, false); }
inline void* bsc_pool_zero_malloc(size_t n) { return BscMemPool::instance().alloc(n, true); }
inline void bsc_pool_free(void* p) { BscMemPool::instance().dealloc(p); }

inline void bsc_init_once() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        bsc_init_full(LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING,
                      &bsc_pool_malloc, &bsc_pool_zero_malloc, &bsc_pool_free);
    });
}

inline void emit_chunk_progress(size_t chunk_len, double prog_scale = 1.0, size_t comp_len = 0) {
    if ((chunk_len == 0 && comp_len == 0) ||
        prog_scale <= 0.0 ||
        t_prog_suppress_depth > 0 ||
        !g_emit_progress.load(std::memory_order_relaxed) ||
        !g_prog_track_payload.load(std::memory_order_relaxed)) {
        return;
    }
    size_t reported = 0;
    if (chunk_len > 0) {
        reported = (prog_scale == 1.0)
            ? chunk_len
            : std::max<size_t>(1, static_cast<size_t>(static_cast<double>(chunk_len) * prog_scale));
    }
    static std::mutex prog_mtx;
    std::lock_guard<std::mutex> lock(prog_mtx);
    {
        uint64_t total = g_prog_total_bytes.load(std::memory_order_relaxed);
        if (total > 0) {
            uint64_t done = (reported > 0)
                ? (g_prog_done_bytes.fetch_add(static_cast<uint64_t>(reported), std::memory_order_relaxed) + static_cast<uint64_t>(reported))
                : g_prog_done_bytes.load(std::memory_order_relaxed);
            uint64_t comp_done = (comp_len > 0)
                ? (g_prog_comp_bytes.fetch_add(static_cast<uint64_t>(comp_len), std::memory_order_relaxed) + static_cast<uint64_t>(comp_len))
                : g_prog_comp_bytes.load(std::memory_order_relaxed);
            uint64_t clamped_done = std::min(done, total);
            int global_pct = 20 + static_cast<int>((clamped_done * 75ULL) / total);
            if (global_pct > 95) global_pct = 95;
            std::cout << "[PROGRESS] " << global_pct << " Compressing "
                      << clamped_done << " " << total << " " << comp_done << "\n" << std::flush;
        }
    }
}

// BSC Parallel Compression / Decompression with default QLFC_FAST (3)
inline std::atomic<int> g_max_threads{0};
inline std::atomic<int> g_free_threads{0};
inline std::atomic<int> g_active_buckets{0};
inline std::atomic<int> g_active_bucket_workers{0};
inline thread_local int g_tl_decode_threads = 0;
inline thread_local bool g_tl_is_primary_bucket = false;

struct ThreadBorrow {
    int extra = 0;
    explicit ThreadBorrow(int want_total) noexcept {
        int want_extra = std::max(0, want_total - 1);
        while (want_extra > 0) {
            int cur = g_free_threads.load(std::memory_order_relaxed);
            if (cur <= 0) break;
            int take = std::min(cur, want_extra);
            if (g_free_threads.compare_exchange_weak(cur, cur - take, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                extra = take;
                break;
            }
        }
    }
    ~ThreadBorrow() {
        if (extra > 0) {
            g_free_threads.fetch_add(extra, std::memory_order_release);
        }
    }
    int total() const noexcept { return 1 + extra; }
    ThreadBorrow(const ThreadBorrow&) = delete;
    ThreadBorrow& operator=(const ThreadBorrow&) = delete;
};

inline void available_ram_bytes(uint64_t& avail_out, uint64_t& total_out) {
#ifdef _WIN32
    static uint64_t s_total = 0;
    static std::once_flag s_total_once;
    static std::atomic<int64_t> s_last_ms{0};
    static std::atomic<uint64_t> s_avail{4ULL * 1024 * 1024 * 1024};
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t prev_ms = s_last_ms.load(std::memory_order_relaxed);
    if (s_total == 0 || (now_ms - prev_ms) >= 50) {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            std::call_once(s_total_once, [&]() { s_total = static_cast<uint64_t>(ms.ullTotalPhys); });
            s_avail.store(static_cast<uint64_t>(ms.ullAvailPhys), std::memory_order_relaxed);
            s_last_ms.store(now_ms, std::memory_order_relaxed);
        }
    }
    if (s_total > 0) {
        avail_out = s_avail.load(std::memory_order_relaxed);
        total_out = s_total;
        return;
    }
#endif
    avail_out = 4ULL * 1024 * 1024 * 1024;
    total_out = 8ULL * 1024 * 1024 * 1024;
}

inline uint64_t compute_ram_budget() {
    static uint64_t s_env_budget = 0;
    static std::once_flag s_env_once;
    std::call_once(s_env_once, [&]() {
        if (const char* env_mb = std::getenv("PRISM_RAM_BUDGET_MB")) {
            unsigned long long mb = std::strtoull(env_mb, nullptr, 10);
            if (mb >= 128ULL) {
                s_env_budget = static_cast<uint64_t>(mb) << 20;
            }
        }
    });
    if (s_env_budget > 0) return s_env_budget;
    uint64_t avail = 0, total = 0;
    available_ram_bytes(avail, total);
    return std::max<uint64_t>(256ULL << 20, std::min<uint64_t>(avail * 70ULL / 100ULL, total * 75ULL / 100ULL));
}

inline int global_thread_limit() {
    int g = g_max_threads.load(std::memory_order_relaxed);
    if (g > 0) return g;
    return std::max(1, omp_get_max_threads());
}

inline int worker_thread_limit() {
    int m = global_thread_limit();
    if (g_tl_decode_threads > 0) return std::min(m, g_tl_decode_threads);
    int act = g_active_buckets.load(std::memory_order_relaxed);
    if (act > 1) {
        int base = std::max(1, m / act);
        if (g_tl_is_primary_bucket) {
            return std::max(1, m - base * (act - 1));
        }
        return base;
    }
    return m;
}

inline int decode_thread_limit() {
    return worker_thread_limit();
}

class SharedChunkPool {
public:
    static SharedChunkPool& instance() {
        static SharedChunkPool pool;
        return pool;
    }

    template <typename Fn>
    void parallel_for(int n, int max_workers, int slots_per_worker, Fn&& fn) {
        parallel_for(n, max_workers, slots_per_worker, 0ULL, std::forward<Fn>(fn), 0ULL);
    }

    template <typename Fn>
    void parallel_for(int n, int max_workers, int slots_per_worker, uint64_t est_ram_per_worker, Fn&& fn, uint64_t priority = 0ULL) {
        if (n <= 0) return;
        const int limit = global_thread_limit();
        const int slots = std::max(1, std::min(slots_per_worker, limit));
        const int max_w = std::max(1, std::min(n, max_workers));
        const bool sup = (t_prog_suppress_depth > 0);
        const bool is_nested = (g_tl_pool_depth > 0);

        struct DepthGuard {
            bool sup_prog;
            DepthGuard(bool s) : sup_prog(s) {
                ++g_tl_pool_depth;
                if (sup_prog) ++t_prog_suppress_depth;
            }
            ~DepthGuard() {
                if (sup_prog) --t_prog_suppress_depth;
                --g_tl_pool_depth;
            }
        };

        if (n == 1 || max_w <= 1 || limit <= 1) {
            const bool bypass_wait = (n == 1 && est_ram_per_worker <= (8ULL << 20));
            {
                std::unique_lock<std::mutex> lk(mtx_);
                if (!bypass_wait && g_tl_pool_depth == 0 && limit > 1) {
                    cv_.wait(lk, [&]() {
                        if (running_slots_ == 0) return true;
                        if (running_slots_ + slots > limit) return false;
                        if (active_codec_ram_ == 0 || est_ram_per_worker == 0) return true;
                        return active_codec_ram_ + est_ram_per_worker <= compute_ram_budget();
                    });
                }
                running_slots_ += slots;
                active_codec_ram_ += est_ram_per_worker;
            }
            struct SlotGuard {
                SharedChunkPool* p;
                int s;
                uint64_t ram;
                ~SlotGuard() {
                    std::lock_guard<std::mutex> lk(p->mtx_);
                    p->running_slots_ -= s;
                    p->active_codec_ram_ = (p->active_codec_ram_ >= ram) ? (p->active_codec_ram_ - ram) : 0;
                    p->cv_.notify_all();
                }
            } sg{this, slots, est_ram_per_worker};
            DepthGuard dg(false);
            for (int i = 0; i < n; ++i) {
                fn(i);
            }
            return;
        }

        Job job;
        job.n = n;
        job.max_workers = max_w;
        job.slots_per_worker = slots;
        job.est_ram_per_worker = est_ram_per_worker;
        job.suppress_prog = sup;
        job.priority = priority;
        job.fn = [&](int idx) { fn(idx); };

        std::unique_lock<std::mutex> lk(mtx_);
        ensure_workers_locked(limit);
        jobs_.push_back(&job);
        // If nested inside an active worker holding 1 slot, temporarily yield it to prevent deadlock.
        if (is_nested && running_slots_ > 0) --running_slots_;
        cv_.notify_all();

        auto caller_can_take = [&]() {
            if (job.next_idx >= job.n) return true;
            if (job.active_workers >= job.max_workers) return false;
            if (running_slots_ == 0) return true;
            if (running_slots_ + slots > limit) return false;
            if (active_codec_ram_ == 0 || est_ram_per_worker == 0) return true;
            return active_codec_ram_ + est_ram_per_worker <= compute_ram_budget();
        };
        while (job.next_idx < job.n) {
            if (!caller_can_take()) {
                if (try_run_other_job_locked(lk, &job, limit)) continue;
                cv_.wait(lk, caller_can_take);
                if (job.next_idx >= job.n) break;
            }
            int idx = job.next_idx++;
            ++job.active_workers;
            running_slots_ += slots;
            active_codec_ram_ += est_ram_per_worker;
            lk.unlock();

            std::exception_ptr local_err;
            try {
                DepthGuard dg(false);
                job.fn(idx);
            } catch (...) {
                local_err = std::current_exception();
            }

            lk.lock();
            if (local_err && !job.err) job.err = local_err;
            --job.active_workers;
            running_slots_ -= slots;
            active_codec_ram_ = (active_codec_ram_ >= est_ram_per_worker) ? (active_codec_ram_ - est_ram_per_worker) : 0;
            ++job.completed;
            if (job.completed == job.n) job.done_cv.notify_one();
            cv_.notify_all();
        }

        // Deadlock-free work-helping while waiting for remaining chunks of our job
        while (job.completed < job.n) {
            if (!try_run_other_job_locked(lk, &job, limit)) {
                job.done_cv.wait(lk, [&]() { return job.completed == job.n || has_runnable_other_locked(&job, limit); });
            }
        }
        if (is_nested) ++running_slots_;
        jobs_.erase(std::remove(jobs_.begin(), jobs_.end(), &job), jobs_.end());
        std::exception_ptr err = job.err;
        lk.unlock();

        if (err) std::rethrow_exception(err);
    }

    bool try_acquire_extra_slot() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_slots_ >= global_thread_limit()) return false;
        for (Job* j : jobs_) {
            if (j->next_idx < j->n) return false;
        }
        ++running_slots_;
        return true;
    }

    void release_extra_slot() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_slots_ > 0) --running_slots_;
        cv_.notify_all();
    }

    ~SharedChunkPool() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
            cv_.notify_all();
        }
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

private:
    struct Job {
        int n = 0;
        int max_workers = 1;
        int slots_per_worker = 1;
        uint64_t est_ram_per_worker = 0;
        uint64_t priority = 0;
        bool suppress_prog = false;
        int next_idx = 0;
        int active_workers = 0;
        int completed = 0;
        std::function<void(int)> fn;
        std::exception_ptr err;
        std::condition_variable done_cv;
    };

    SharedChunkPool() = default;

    void ensure_workers_locked(int want) {
        while (static_cast<int>(workers_.size()) < want) {
            workers_.emplace_back([this]() { worker_loop(); });
        }
    }

    Job* pick_best_job_locked(int limit, Job* exclude, int& out_slots) {
        uint64_t budget = 0;
        bool budget_ready = false;
        Job* chosen = nullptr;
        int jslots = 1;
        for (Job* j : jobs_) {
            if (j == exclude) continue;
            int s = std::min(j->slots_per_worker, limit);
            if (j->next_idx < j->n &&
                j->active_workers < j->max_workers &&
                running_slots_ + s <= limit) {
                bool ram_ok = (active_codec_ram_ == 0 || j->est_ram_per_worker == 0);
                if (!ram_ok) {
                    if (!budget_ready) {
                        budget = compute_ram_budget();
                        budget_ready = true;
                    }
                    ram_ok = (active_codec_ram_ + j->est_ram_per_worker <= budget);
                }
                if (ram_ok && (!chosen || j->priority > chosen->priority)) {
                    chosen = j;
                    jslots = s;
                }
            }
        }
        out_slots = jslots;
        return chosen;
    }

    bool has_runnable_other_locked(Job* exclude, int limit) {
        int dummy = 1;
        return pick_best_job_locked(limit, exclude, dummy) != nullptr;
    }

    bool try_run_other_job_locked(std::unique_lock<std::mutex>& lk, Job* exclude, int limit) {
        int jslots = 1;
        Job* chosen = pick_best_job_locked(limit, exclude, jslots);
        if (!chosen) return false;
        int idx = chosen->next_idx++;
        ++chosen->active_workers;
        running_slots_ += jslots;
        uint64_t est_ram = chosen->est_ram_per_worker;
        bool sup = chosen->suppress_prog;
        active_codec_ram_ += est_ram;
        lk.unlock();

        std::exception_ptr local_err;
        try {
            ++g_tl_pool_depth;
            if (sup) ++t_prog_suppress_depth;
            chosen->fn(idx);
            if (sup) --t_prog_suppress_depth;
            --g_tl_pool_depth;
        } catch (...) {
            if (sup) --t_prog_suppress_depth;
            --g_tl_pool_depth;
            local_err = std::current_exception();
        }

        lk.lock();
        if (local_err && !chosen->err) chosen->err = local_err;
        --chosen->active_workers;
        running_slots_ -= jslots;
        active_codec_ram_ = (active_codec_ram_ >= est_ram) ? (active_codec_ram_ - est_ram) : 0;
        ++chosen->completed;
        if (chosen->completed == chosen->n) chosen->done_cv.notify_one();
        cv_.notify_all();
        return true;
    }

    void worker_loop() {
        std::unique_lock<std::mutex> lk(mtx_);
        for (;;) {
            int limit = global_thread_limit();
            int jslots = 1;
            Job* chosen = pick_best_job_locked(limit, nullptr, jslots);
            if (!chosen) {
                if (stop_) break;
                cv_.wait(lk);
                continue;
            }
            int idx = chosen->next_idx++;
            ++chosen->active_workers;
            running_slots_ += jslots;
            uint64_t est_ram = chosen->est_ram_per_worker;
            bool sup = chosen->suppress_prog;
            active_codec_ram_ += est_ram;
            lk.unlock();

            std::exception_ptr local_err;
            try {
                ++g_tl_pool_depth;
                if (sup) ++t_prog_suppress_depth;
                chosen->fn(idx);
                if (sup) --t_prog_suppress_depth;
                --g_tl_pool_depth;
            } catch (...) {
                if (sup) --t_prog_suppress_depth;
                --g_tl_pool_depth;
                local_err = std::current_exception();
            }

            lk.lock();
            if (local_err && !chosen->err) chosen->err = local_err;
            --chosen->active_workers;
            running_slots_ -= jslots;
            active_codec_ram_ = (active_codec_ram_ >= est_ram) ? (active_codec_ram_ - est_ram) : 0;
            ++chosen->completed;
            if (chosen->completed == chosen->n) chosen->done_cv.notify_one();
            cv_.notify_all();
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::thread> workers_;
    std::vector<Job*> jobs_;
    bool stop_ = false;
    int running_slots_ = 0;
    uint64_t active_codec_ram_ = 0;
};
inline ByteVec bsc_parallel_compress(const uint8_t* src, size_t len, int coder = 3, int lzp_hash = 15, int lzp_min = 72, int num_chunks_arg = 0, double prog_scale = 1.0) {
    bsc_init_once();
    uint64_t bsc_avail_r = 0, bsc_total_r = 0;
    available_ram_bytes(bsc_avail_r, bsc_total_r);
    if (g_comp_level >= 9 && !g_fast_mode &&
        (coder == LIBBSC_CODER_QLFC_FAST ||
         (len >= 32ULL * 1024 * 1024 && bsc_avail_r >= (8ULL << 30)))) {
        coder = LIBBSC_CODER_QLFC_ADAPTIVE;
        if (lzp_hash > 0) {
            lzp_hash = 17;
            lzp_min = 32;
        }
    } else if (g_fast_mode) {
        if (coder == LIBBSC_CODER_QLFC_STATIC || coder == LIBBSC_CODER_QLFC_ADAPTIVE) {
            coder = LIBBSC_CODER_QLFC_FAST;
        }
        if (lzp_hash > 0) {
            lzp_hash = (g_comp_level <= 1) ? 12 : 14;
            lzp_min = (g_comp_level <= 1) ? 96 : 64;
        }
    } else if (g_comp_level >= 5 && coder == LIBBSC_CODER_QLFC_FAST) {
        coder = (g_comp_level < 7 && len >= 4ULL * 1024 * 1024) ? LIBBSC_CODER_QLFC_FAST : LIBBSC_CODER_QLFC_STATIC;
        if (lzp_hash > 0) {
            lzp_hash = 16;
            lzp_min = 48;
        }
    }
    if (len == 0) {
        ByteVec header(16, 0);
        const char* magic = "PBSC";
        std::memcpy(header.data(), magic, 4);
        uint64_t orig_size = 0;
        uint32_t num_chunks = 0;
        std::memcpy(header.data() + 4, &orig_size, 8);
        std::memcpy(header.data() + 12, &num_chunks, 4);
        return header;
    }

    int max_t = worker_thread_limit();
    int chunk_t = global_thread_limit();
    int num_chunks = num_chunks_arg;
    if (num_chunks <= 0) {
        if (len < 524288) {
            num_chunks = 1;
        } else if (g_comp_level >= 9 && !g_fast_mode) {
            size_t target_block = (bsc_avail_r >= (8ULL << 30))
                ? (64ULL * 1024 * 1024)
                : (32ULL * 1024 * 1024);
            num_chunks = std::max(1, (int)((len + target_block - 1) / target_block));
        } else if (g_comp_level >= 5 && !g_fast_mode) {
            if (chunk_t == 1 && len <= 64ULL * 1024 * 1024) {
                num_chunks = 1;
            } else if (chunk_t > 1 && len <= 72ULL * 1024 * 1024 * static_cast<size_t>(chunk_t)) {
                size_t target_block = (g_comp_level < 7) ? (8ULL * 1024 * 1024) : (24ULL * 1024 * 1024);
                num_chunks = std::max(1, static_cast<int>((len + target_block - 1) / target_block));
                if (num_chunks < chunk_t && len >= 8ULL * 1024 * 1024) {
                    size_t min_b = (g_comp_level < 7) ? (4ULL * 1024 * 1024) : (8ULL * 1024 * 1024);
                    num_chunks = std::min(chunk_t, std::max(num_chunks, static_cast<int>(len / min_b)));
                } else {
                    num_chunks = std::min(chunk_t, num_chunks);
                }
                if (num_chunks < 1) num_chunks = 1;
            } else {
                size_t max_b = (chunk_t == 1) ? (48ULL * 1024 * 1024) : (64ULL * 1024 * 1024);
                int min_c = std::max(1, static_cast<int>((len + max_b - 1) / max_b));
                num_chunks = (chunk_t > 1) ? (((min_c + chunk_t - 1) / chunk_t) * chunk_t) : min_c;
            }
        } else if (g_fast_mode) {
            size_t target_block = (g_comp_level <= 1) ? (4ULL * 1024 * 1024) : (8ULL * 1024 * 1024);
            num_chunks = std::max(1, static_cast<int>((len + target_block - 1) / target_block));
        } else if (len <= 8 * 1024 * 1024) {
            num_chunks = std::min(12, std::max(2, (int)((len + 524287) / 524288)));
        } else if (len <= 36 * 1024 * 1024) {
            num_chunks = 12;
        } else if (!g_fast_mode) {
            size_t target_block = 8ULL * 1024 * 1024;
            int raw_chunks = (int)((len + target_block - 1) / target_block);
            num_chunks = std::max(6, ((raw_chunks + 5) / 6) * 6);
        } else {
            int raw_chunks = (int)((len + (3ULL * 1024 * 1024 - 1)) / (3ULL * 1024 * 1024));
            num_chunks = ((raw_chunks + 5) / 6) * 6;
        }
    }
    if (num_chunks < 1) num_chunks = 1;
    // Idle-core upgrade: use QLFC_STATIC instead of QLFC_FAST when <= half the threads are busy.
    if (g_comp_level >= 5 && g_comp_level < 7 && !g_fast_mode &&
        coder == LIBBSC_CODER_QLFC_FAST && num_chunks <= chunk_t / 2) {
        coder = LIBBSC_CODER_QLFC_STATIC;
    }

    std::vector<size_t> chunk_sizes(num_chunks);
    std::vector<size_t> chunk_offsets(num_chunks);
    size_t base_chunk = len / num_chunks;
    size_t rem = len % num_chunks;
    size_t cur_off = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base_chunk + (i < (int)rem ? 1 : 0);
        chunk_offsets[i] = cur_off;
        cur_off += chunk_sizes[i];
    }

    std::vector<ByteVec> comp_chunks(num_chunks);
    std::vector<size_t> comp_sizes(num_chunks, 0);
    std::vector<uint8_t> is_raw(num_chunks, 0);
    std::vector<uint32_t> raw_len_vec(num_chunks);
    const size_t single_hdr_prefix = (num_chunks == 1) ? 24ULL : 0ULL;

    size_t max_chunk_len = 0;
    for (int i = 0; i < num_chunks; ++i) {
        raw_len_vec[i] = (uint32_t)chunk_sizes[i];
        if (chunk_sizes[i] > max_chunk_len) max_chunk_len = chunk_sizes[i];
    }

    uint64_t est_bsc = std::max<uint64_t>(1ULL, static_cast<uint64_t>(max_chunk_len) * 6ULL);
    int limit_t = global_thread_limit();
    int bsc_ram_cap = std::max(1, std::min(limit_t, std::min(num_chunks, static_cast<int>(compute_ram_budget() / est_bsc))));
    int features = (num_chunks == 1 && len >= 262144 && !omp_in_parallel() && g_tl_pool_depth == 0 && max_t > 1)
        ? (LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING)
        : LIBBSC_FEATURE_FASTMODE;

    SharedChunkPool::instance().parallel_for(num_chunks, bsc_ram_cap, 1, est_bsc, [&](int i) {
        size_t chunk_off = chunk_offsets[i];
        size_t c_len = chunk_sizes[i];
        size_t cap = c_len + LIBBSC_HEADER_SIZE + 64;

        ByteVec out_buf(single_hdr_prefix + cap);
        int res = bsc_compress(src + chunk_off, out_buf.data() + single_hdr_prefix, (int)c_len, lzp_hash, lzp_min, LIBBSC_BLOCKSORTER_BWT, coder, features);
        if (res > 0) {
            uint64_t bsc_avail_r = 0, bsc_total_r = 0;
            available_ram_bytes(bsc_avail_r, bsc_total_r);
            if (num_chunks == 1 && static_cast<size_t>(res) < cap * 3 / 4 && bsc_avail_r < (4ULL << 30)) {
                ByteVec shrunk(single_hdr_prefix + static_cast<size_t>(res));
                std::memcpy(shrunk.data() + single_hdr_prefix, out_buf.data() + single_hdr_prefix, static_cast<size_t>(res));
                out_buf = std::move(shrunk);
            } else {
                out_buf.resize(single_hdr_prefix + static_cast<size_t>(res));
            }
            comp_chunks[i] = std::move(out_buf);
            comp_sizes[i] = (size_t)res;
        } else {
            int s_res = bsc_store(src + chunk_off, out_buf.data() + single_hdr_prefix, (int)c_len, features);
            if (s_res > 0) {
                out_buf.resize(single_hdr_prefix + static_cast<size_t>(s_res));
                comp_chunks[i] = std::move(out_buf);
                comp_sizes[i] = (size_t)s_res;
            } else {
                ByteVec().swap(out_buf);
                is_raw[i] = 1;
                comp_sizes[i] = c_len;
            }
        }
        emit_chunk_progress(c_len, prog_scale, comp_sizes[i]);
    });

    if (num_chunks == 1 && !is_raw[0]) {
        ByteVec container = std::move(comp_chunks[0]);
        uint8_t* ptr = container.data();
        std::memcpy(ptr, "PBSC", 4);
        uint64_t orig_size = static_cast<uint64_t>(len);
        std::memcpy(ptr + 4, &orig_size, 8);
        uint32_t n_u32 = 1U;
        std::memcpy(ptr + 12, &n_u32, 4);
        uint32_t r_l = raw_len_vec[0];
        uint32_t c_l = static_cast<uint32_t>(comp_sizes[0]);
        std::memcpy(ptr + 16, &r_l, 4);
        std::memcpy(ptr + 20, &c_l, 4);
        return container;
    }

    size_t total_header_size = 4 + 8 + 4 + num_chunks * 8;
    size_t total_payload_size = 0;
    for (int i = 0; i < num_chunks; ++i) total_payload_size += comp_sizes[i];

    ByteVec container(total_header_size + total_payload_size);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "PBSC", 4); ptr += 4;
    uint64_t orig_size = (uint64_t)len;
    std::memcpy(ptr, &orig_size, 8); ptr += 8;
    uint32_t n_chunks_u32 = (uint32_t)num_chunks;
    std::memcpy(ptr, &n_chunks_u32, 4); ptr += 4;

    for (int i = 0; i < num_chunks; ++i) {
        uint32_t r_l = raw_len_vec[i];
        uint32_t c_l = (uint32_t)comp_sizes[i];
        std::memcpy(ptr, &r_l, 4); ptr += 4;
        std::memcpy(ptr, &c_l, 4); ptr += 4;
    }

    for (int i = 0; i < num_chunks; ++i) {
        if (is_raw[i]) {
            if (comp_sizes[i] > 0) std::memcpy(ptr, src + chunk_offsets[i], comp_sizes[i]);
        } else {
            if (comp_sizes[i] > 0) std::memcpy(ptr, comp_chunks[i].data() + single_hdr_prefix, comp_sizes[i]);
            ByteVec().swap(comp_chunks[i]);
        }
        ptr += comp_sizes[i];
    }

    return container;
}

inline std::mutex& bsc_mt_decode_mutex() {
    static std::mutex m;
    return m;
}

inline ByteVec bsc_parallel_decompress(const uint8_t* src, size_t len) {
    bsc_init_once();
    if (len < 16) throw std::runtime_error("Invalid BSC container: too short");
    if (std::memcmp(src, "PBSC", 4) != 0) throw std::runtime_error("Invalid BSC container magic");

    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);
    uint32_t num_chunks = 0;
    std::memcpy(&num_chunks, src + 12, 4);

    if (orig_size == 0) return ByteVec();

    size_t header_size = 4 + 8 + 4 + (size_t)num_chunks * 8;
    if (len < header_size) throw std::runtime_error("Invalid BSC container header size");

    const uint8_t* meta_ptr = src + 16;
    const uint8_t* payload_ptr = src + header_size;

    if (num_chunks == 1) {
        uint32_t r_len = 0, c_len = 0;
        std::memcpy(&r_len, meta_ptr, 4);
        std::memcpy(&c_len, meta_ptr + 4, 4);
        if (c_len > len - header_size || r_len != orig_size) {
            throw std::runtime_error("Invalid BSC single-chunk container");
        }
        ByteVec out(orig_size);
        if (c_len == r_len) {
            std::memcpy(out.data(), payload_ptr, r_len);
            return out;
        }
        int d_threads = decode_thread_limit();
        const bool force_heavy_mt = (c_len >= (12ULL << 20) && r_len >= (24ULL << 20) && !omp_in_parallel() && global_thread_limit() > 1);
        int features = (force_heavy_mt || (orig_size >= 262144 && !omp_in_parallel() && g_tl_pool_depth == 0 && d_threads > 1))
            ? (LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING)
            : LIBBSC_FEATURE_FASTMODE;
        int res = 0;
        if (force_heavy_mt) {
            std::lock_guard<std::mutex> lk(bsc_mt_decode_mutex());
            res = bsc_decompress(payload_ptr, (int)c_len, out.data(), (int)r_len, features);
        } else {
            res = bsc_decompress(payload_ptr, (int)c_len, out.data(), (int)r_len, features);
        }
        if (res != LIBBSC_NO_ERROR) throw std::runtime_error("BSC single-chunk decompression failed");
        return out;
    }

    std::vector<uint32_t> raw_lens(num_chunks);
    std::vector<uint32_t> comp_lens(num_chunks);
    std::vector<size_t> payload_offsets(num_chunks);
    std::vector<size_t> raw_offsets(num_chunks);

    size_t current_payload_off = 0;
    size_t current_raw_off = 0;
    const size_t max_payload = len - header_size;
    for (uint32_t i = 0; i < num_chunks; ++i) {
        std::memcpy(&raw_lens[i], meta_ptr, 4); meta_ptr += 4;
        std::memcpy(&comp_lens[i], meta_ptr, 4); meta_ptr += 4;
        if (comp_lens[i] > max_payload - current_payload_off) {
            throw std::runtime_error("Invalid BSC container payload truncated");
        }
        if (raw_lens[i] > orig_size - current_raw_off) {
            throw std::runtime_error("Invalid BSC container raw size overflow");
        }
        payload_offsets[i] = current_payload_off;
        current_payload_off += comp_lens[i];
        raw_offsets[i] = current_raw_off;
        current_raw_off += raw_lens[i];
    }

    if (current_raw_off != orig_size) {
        throw std::runtime_error("Invalid BSC container raw size mismatch");
    }

    ByteVec out(orig_size);
    int d_threads = decode_thread_limit();
    const bool can_heavy_mt = (!omp_in_parallel() && global_thread_limit() > 1);
    std::vector<int> normal_chunks, heavy_chunks;
    normal_chunks.reserve(num_chunks);
    for (int i = 0; i < (int)num_chunks; ++i) {
        if (can_heavy_mt && comp_lens[i] < raw_lens[i] &&
            comp_lens[i] >= (12ULL << 20) && raw_lens[i] >= (24ULL << 20)) {
            heavy_chunks.push_back(i);
        } else {
            normal_chunks.push_back(i);
        }
    }
    if (normal_chunks.size() > 1) {
        std::sort(normal_chunks.begin(), normal_chunks.end(), [&](int a, int b) { return comp_lens[a] > comp_lens[b]; });
    }
    if (heavy_chunks.size() > 1) {
        std::sort(heavy_chunks.begin(), heavy_chunks.end(), [&](int a, int b) { return comp_lens[a] > comp_lens[b]; });
    }

    std::atomic<bool> failed{false};
    if (!normal_chunks.empty()) {
        SharedChunkPool::instance().parallel_for(static_cast<int>(normal_chunks.size()), d_threads, 1, 0ULL, [&](int oi) {
            int i = normal_chunks[oi];
            if (failed.load(std::memory_order_relaxed)) return;
            size_t out_off = raw_offsets[i];

            const uint8_t* c_src = payload_ptr + payload_offsets[i];
            size_t c_len = comp_lens[i];
            size_t r_len = raw_lens[i];

            if (c_len == r_len) {
                std::memcpy(out.data() + out_off, c_src, r_len);
            } else {
                int res = bsc_decompress(c_src, (int)c_len, out.data() + out_off, (int)r_len, LIBBSC_FEATURE_FASTMODE);
                if (res != LIBBSC_NO_ERROR) {
                    failed.store(true, std::memory_order_relaxed);
                }
            }
        }, static_cast<uint64_t>(orig_size));
    }
    for (int i : heavy_chunks) {
        if (failed.load(std::memory_order_relaxed)) break;
        size_t out_off = raw_offsets[i];
        const uint8_t* c_src = payload_ptr + payload_offsets[i];
        size_t c_len = comp_lens[i];
        size_t r_len = raw_lens[i];
        std::lock_guard<std::mutex> lk(bsc_mt_decode_mutex());
        int res = bsc_decompress(c_src, (int)c_len, out.data() + out_off, (int)r_len, LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING);
        if (res != LIBBSC_NO_ERROR) {
            failed.store(true, std::memory_order_relaxed);
        }
    }

    if (failed.load(std::memory_order_relaxed)) throw std::runtime_error("BSC parallel decompression failed");
    return out;
}

// LZMA Parallel Compression / Decompression with extended signature
inline ByteVec lzma_parallel_compress(const uint8_t* src, size_t len, int dict_mb = 8, int fb = 64, int mc = 16, int num_chunks_arg = 0, int lc = 3, int lp = 0, int pb = 2, int level = 5, double prog_scale = 1.0) {
    if (len == 0) {
        ByteVec header(16, 0);
        std::memcpy(header.data(), "PLZM", 4);
        return header;
    }
    if (g_fast_mode) {
        dict_mb = (g_comp_level <= 1) ? 2 : 4;
        fb = 16;
        mc = (g_comp_level <= 1) ? 4 : 8;
        level = (g_comp_level <= 1) ? 1 : 3;
    }

    int num_chunks = num_chunks_arg;
    if (num_chunks <= 0) {
        if (len < 512ULL * 1024) {
            num_chunks = 1;
        } else if (g_fast_mode && len >= 4ULL * 1024 * 1024) {
            num_chunks = std::min(12, std::max(6, (int)((len + 1572863) / 1572864)));
        } else if (len <= 12 * 1024 * 1024) {
            num_chunks = std::max(1, std::min(6, static_cast<int>(len / (512ULL * 1024))));
        } else {
            num_chunks = std::min(12, std::max(6, (int)((len + 4194303) / 4194304)));
        }
    }
    if (num_chunks < 1) num_chunks = 1;

    std::vector<size_t> chunk_sizes(num_chunks);
    std::vector<size_t> chunk_offsets(num_chunks);
    size_t base_chunk = len / num_chunks;
    size_t rem = len % num_chunks;
    size_t cur_off = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base_chunk + (i < (int)rem ? 1 : 0);
        chunk_offsets[i] = cur_off;
        cur_off += chunk_sizes[i];
    }

    std::vector<ChunkBuf> comp_chunks(num_chunks);
    std::vector<uint32_t> raw_len_vec(num_chunks);

    ThreadBorrow lz_tb(num_chunks > 1 ? std::min(num_chunks, worker_thread_limit()) : 1);
    #pragma omp parallel for num_threads(lz_tb.total()) schedule(dynamic, 1) if(num_chunks > 1)
    for (int i = 0; i < num_chunks; ++i) {
        size_t chunk_off = chunk_offsets[i];
        size_t c_len = chunk_sizes[i];
        raw_len_vec[i] = (uint32_t)c_len;

        CLzmaEncProps props;
        LzmaEncProps_Init(&props);
        props.level = level;
        props.lc = lc;
        props.lp = lp;
        props.pb = pb;
        props.dictSize = std::min<uint32_t>(dict_mb * 1024 * 1024, std::max<uint32_t>(4096, (uint32_t)c_len));
        props.fb = fb;
        props.btMode = g_fast_mode ? 0 : 1;
        props.numHashBytes = 4;
        props.mc = mc;
        props.writeEndMark = 0;
        props.numThreads = 1;

        SizeT dest_len = c_len + 128;
        std::unique_ptr<uint8_t[]> chunk_out(new uint8_t[dest_len + 5]);
        Byte props_encoded[5];
        SizeT props_size = 5;

        SRes res = LzmaEncode(chunk_out.get() + 5, &dest_len, src + chunk_off, (SizeT)c_len, &props, props_encoded, &props_size, 0, NULL, &g_Alloc, &g_Alloc);

        if (res == SZ_OK && (dest_len + 5) < c_len) {
            std::memcpy(chunk_out.get(), props_encoded, 5);
            comp_chunks[i].ptr = std::move(chunk_out);
            comp_chunks[i].size = 5 + (size_t)dest_len;
        } else {
            std::memcpy(chunk_out.get(), src + chunk_off, c_len);
            comp_chunks[i].ptr = std::move(chunk_out);
            comp_chunks[i].size = c_len;
        }
        emit_chunk_progress(c_len, prog_scale, comp_chunks[i].size);
    }

    size_t total_header_size = 4 + 8 + 4 + num_chunks * 8;
    size_t total_payload_size = 0;
    for (int i = 0; i < num_chunks; ++i) total_payload_size += comp_chunks[i].size;

    ByteVec container(total_header_size + total_payload_size);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "PLZM", 4); ptr += 4;
    uint64_t orig_size = (uint64_t)len;
    std::memcpy(ptr, &orig_size, 8); ptr += 8;
    uint32_t n_chunks_u32 = (uint32_t)num_chunks;
    std::memcpy(ptr, &n_chunks_u32, 4); ptr += 4;

    for (int i = 0; i < num_chunks; ++i) {
        uint32_t r_l = raw_len_vec[i];
        uint32_t c_l = (uint32_t)comp_chunks[i].size;
        std::memcpy(ptr, &r_l, 4); ptr += 4;
        std::memcpy(ptr, &c_l, 4); ptr += 4;
    }

    for (int i = 0; i < num_chunks; ++i) {
        std::memcpy(ptr, comp_chunks[i].ptr.get(), comp_chunks[i].size);
        ptr += comp_chunks[i].size;
        comp_chunks[i].ptr.reset();
    }

    return container;
}

inline ByteVec lzma_parallel_decompress(const uint8_t* src, size_t len) {
    if (len < 16) throw std::runtime_error("Invalid LZMA container: too short");
    if (std::memcmp(src, "PLZM", 4) != 0) throw std::runtime_error("Invalid LZMA container magic");

    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);
    uint32_t num_chunks = 0;
    std::memcpy(&num_chunks, src + 12, 4);

    if (orig_size == 0) return ByteVec();

    size_t header_size = 4 + 8 + 4 + (size_t)num_chunks * 8;
    if (len < header_size) throw std::runtime_error("Invalid LZMA container header size");

    const uint8_t* meta_ptr = src + 16;
    const uint8_t* payload_ptr = src + header_size;

    std::vector<uint32_t> raw_lens(num_chunks);
    std::vector<uint32_t> comp_lens(num_chunks);
    std::vector<size_t> payload_offsets(num_chunks);
    std::vector<size_t> raw_offsets(num_chunks);

    size_t current_payload_off = 0;
    size_t current_raw_off = 0;
    for (uint32_t i = 0; i < num_chunks; ++i) {
        std::memcpy(&raw_lens[i], meta_ptr, 4); meta_ptr += 4;
        std::memcpy(&comp_lens[i], meta_ptr, 4); meta_ptr += 4;
        payload_offsets[i] = current_payload_off;
        raw_offsets[i] = current_raw_off;
        current_payload_off += comp_lens[i];
        current_raw_off += raw_lens[i];
    }

    if (header_size + current_payload_off > len) throw std::runtime_error("Invalid LZMA container payload truncated");

    ByteVec out(orig_size);
    std::atomic<bool> failed{false};
    int d_threads = decode_thread_limit();

    SharedChunkPool::instance().parallel_for(static_cast<int>(num_chunks), d_threads, 1, 0ULL, [&](int i) {
        if (failed.load(std::memory_order_relaxed)) return;
        size_t out_off = raw_offsets[i];

        const uint8_t* c_src = payload_ptr + payload_offsets[i];
        size_t c_len = comp_lens[i];
        size_t r_len = raw_lens[i];

        if (c_len == r_len) {
            std::memcpy(out.data() + out_off, c_src, r_len);
        } else {
            if (c_len < 5) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            SizeT dest_len = r_len;
            SizeT src_len_lz = c_len - 5;
            ELzmaStatus status;
            SRes res = LzmaDecode(out.data() + out_off, &dest_len, c_src + 5, &src_len_lz, c_src, 5, LZMA_FINISH_ANY, &status, &g_Alloc);
            if (res != SZ_OK || dest_len != r_len) {
                failed.store(true, std::memory_order_relaxed);
            }
        }
    });

    if (failed.load(std::memory_order_relaxed)) throw std::runtime_error("LZMA parallel decompression failed");
    return out;
}

// Parallel LZMA2 ("PLZ2"): large independent solid LZMA2 blocks, each with large dictionary.
// Container: [4B "PLZ2"][8B orig][4B n] + n*(4B raw_len,4B comp_len,1B prop) + payloads. prop 0xFF => raw stored.
inline ByteVec lzma2_parallel_compress(const uint8_t* src, size_t len, int dict_mb = 16, int fb = 64, int mc = 24, int num_chunks_arg = 0, int lc = 3, int lp = 0, int pb = 2, int level = 6, double prog_scale = 1.0, bool fast_pixel_l9 = false) {
    if (len == 0) {
        ByteVec header(16, 0);
        std::memcpy(header.data(), "PLZ2", 4);
        return header;
    }
    if (g_fast_mode) {
        dict_mb = (g_comp_level <= 1) ? 2 : 4;
        fb = 16;
        mc = (g_comp_level <= 1) ? 4 : 8;
        level = (g_comp_level <= 1) ? 1 : 3;
    }
    int max_t = (g_tl_decode_threads > 0) ? std::min(global_thread_limit(), g_tl_decode_threads) : global_thread_limit();
    int total_t = global_thread_limit();
    bool nested = (omp_in_parallel() != 0 || g_tl_pool_depth > 0);
    int target_t = nested ? 1 : max_t;
    int chunk_t = nested ? 1 : total_t;
    int inner_threads = 1;
    int outer_threads = nested ? 1 : target_t;
    if (dict_mb > 32) outer_threads = std::min(outer_threads, 8);
    uint64_t avail_r = 0, total_r = 0;
    available_ram_bytes(avail_r, total_r);
    const bool low_ram_host = (total_r <= (18ULL << 30)) || (avail_r < (8ULL << 30));
    size_t ultra_tc = (avail_r >= (16ULL << 30)) ? (128ULL * 1024 * 1024)
                    : (low_ram_host ? (64ULL * 1024 * 1024) : (128ULL * 1024 * 1024));

    if (fast_pixel_l9 && g_comp_level >= 9 && !g_fast_mode) {
        dict_mb = 64;
        fb = 128;
        mc = 32;
        level = 9;
        outer_threads = nested ? 1 : target_t;
        inner_threads = 1;
    } else if (g_comp_level >= 9 && !g_fast_mode) {
        dict_mb = (avail_r >= (8ULL << 30)) ? 128 : ((avail_r < (4ULL << 30)) ? 32 : 64);
        fb = 273;
        mc = 64;
        level = 9;
        if (len > ultra_tc) {
            int est_chunks = std::max(1, static_cast<int>((len + ultra_tc - 1) / ultra_tc));
            outer_threads = nested ? 1 : std::max(1, std::min(est_chunks, target_t));
            inner_threads = (!nested && outer_threads * 2 <= target_t) ? 2 : 1;
        } else {
            inner_threads = (target_t >= 2 && len >= 4ULL * 1024 * 1024) ? 2 : 1;
            outer_threads = 1;
        }
    } else if (g_comp_level >= 7 && !g_fast_mode) {
        dict_mb = 32;
        fb = 128;
        mc = 64;
        level = 8;
        outer_threads = std::min(outer_threads, 4);
    } else if (g_comp_level >= 5 && !g_fast_mode) {
        dict_mb = std::min(dict_mb, 16);
        fb = 32;
        mc = 12;
        level = 5;
    }

    int num_chunks = num_chunks_arg;
    if (num_chunks <= 0 && fast_pixel_l9 && g_comp_level >= 9 && !g_fast_mode) {
        size_t tc = 48ULL * 1024 * 1024;
        num_chunks = (len < 4ULL * 1024 * 1024) ? 1 : std::max(1, static_cast<int>((len + tc - 1) / tc));
        if (num_chunks < chunk_t && len >= 24ULL * 1024 * 1024) {
            num_chunks = std::min(chunk_t, std::max(num_chunks, static_cast<int>(len / (24ULL * 1024 * 1024))));
        }
    } else if (num_chunks <= 0 && g_comp_level >= 9 && !g_fast_mode) {
        num_chunks = (len > ultra_tc) ? std::max(1, static_cast<int>((len + ultra_tc - 1) / ultra_tc)) : 1;
    } else if (num_chunks <= 0 && g_comp_level >= 7 && !g_fast_mode) {
        size_t tc = 48ULL * 1024 * 1024;
        num_chunks = (len < 4ULL * 1024 * 1024) ? 1 : std::max(2, (int)((len + tc - 1) / tc));
    } else if (num_chunks <= 0 && g_comp_level >= 5 && !g_fast_mode) {
        if (chunk_t == 1 && len <= 64ULL * 1024 * 1024) {
            num_chunks = 1;
        } else if (chunk_t > 1 && len <= 72ULL * 1024 * 1024 * static_cast<size_t>(chunk_t)) {
            size_t tc = 8ULL * 1024 * 1024;
            num_chunks = std::max(1, static_cast<int>((len + tc - 1) / tc));
            if (num_chunks < chunk_t && len >= 8ULL * 1024 * 1024) {
                num_chunks = std::min(chunk_t, std::max(num_chunks, static_cast<int>(len / (4ULL * 1024 * 1024))));
            } else {
                num_chunks = std::min(chunk_t, num_chunks);
            }
            if (num_chunks < 1) num_chunks = 1;
        } else {
            size_t max_b = (chunk_t == 1) ? (32ULL * 1024 * 1024) : (64ULL * 1024 * 1024);
            int min_c = std::max(1, static_cast<int>((len + max_b - 1) / max_b));
            num_chunks = (chunk_t > 1) ? (((min_c + chunk_t - 1) / chunk_t) * chunk_t) : min_c;
        }
    } else if (num_chunks <= 0 && g_fast_mode) {
        size_t tc = (g_comp_level <= 1) ? (4ULL * 1024 * 1024) : (8ULL * 1024 * 1024);
        num_chunks = (len < 256ULL * 1024) ? 1 : std::max(1, static_cast<int>((len + tc - 1) / tc));
        if (num_chunks < chunk_t && len >= 2ULL * 1024 * 1024) {
            num_chunks = std::min(chunk_t, std::max(num_chunks, static_cast<int>(len / (1ULL * 1024 * 1024))));
        }
    }
    if (num_chunks <= 0) {
        if (len < 256ULL * 1024) {
            num_chunks = 1;
        } else if (len < 4ULL * 1024 * 1024) {
            num_chunks = std::min(chunk_t, std::max(2, (int)((len + 1048575) / 1048576)));
        } else {
            size_t target_chunk = 16ULL * 1024 * 1024;
            int raw_chunks = (int)((len + target_chunk - 1) / target_chunk);
            num_chunks = std::max(chunk_t, raw_chunks);
            if (chunk_t > 1 && num_chunks > chunk_t) {
                num_chunks = ((num_chunks + chunk_t - 1) / chunk_t) * chunk_t;
            }
        }
    }
    if (num_chunks < 1) num_chunks = 1;

    std::vector<size_t> chunk_sizes(num_chunks);
    std::vector<size_t> chunk_offsets(num_chunks);
    size_t base_chunk = len / num_chunks;
    size_t rem = len % num_chunks;
    size_t cur_off = 0;
    size_t max_c_len = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base_chunk + (i < (int)rem ? 1 : 0);
        chunk_offsets[i] = cur_off;
        cur_off += chunk_sizes[i];
        if (chunk_sizes[i] > max_c_len) max_c_len = chunk_sizes[i];
    }

    uint64_t actual_dict = std::min<uint64_t>(static_cast<uint64_t>(dict_mb) << 20, std::max<uint64_t>(65536ULL, static_cast<uint64_t>(max_c_len)));
    uint64_t est_worker = actual_dict * 10ULL + 32ULL * 1024 * 1024;
    int ram_outer = std::max(1, static_cast<int>(compute_ram_budget() / std::max<uint64_t>(1ULL, est_worker)));
    int want_outer = std::max(1, std::min(outer_threads, std::min(num_chunks, ram_outer)));
    int want_inner = inner_threads;
    const bool idle_cores = (num_chunks == 1 || want_outer < target_t);
    const bool allow_l9_2t = (g_comp_level >= 9 && max_c_len > (16ULL << 20))
                                 ? (!nested && idle_cores && target_t >= 2)
                                 : (dict_mb <= 32 || max_c_len <= (16ULL << 20));
    if (num_chunks == 1 && !nested && total_t >= 2 && len >= (1ULL << 20) && !g_fast_mode && g_comp_level >= 5 && allow_l9_2t) {
        want_inner = 2;
    } else if (want_outer < target_t && want_inner == 1 && target_t >= want_outer * 2 && max_c_len >= 4ULL * 1024 * 1024 && allow_l9_2t) {
        want_inner = std::min(2, target_t / want_outer);
    }
    outer_threads = want_outer;
    inner_threads = want_inner;

    std::vector<ByteVec> comp_chunks(num_chunks);
    std::vector<size_t> comp_sizes(num_chunks, 0);
    std::vector<uint8_t> prop_bytes(num_chunks, 0xFF);
    const size_t single_hdr_prefix = (num_chunks == 1) ? 25ULL : 0ULL;

    SharedChunkPool::instance().parallel_for(num_chunks, outer_threads, inner_threads, est_worker, [&](int oi) {
        int i = (oi == 0) ? (num_chunks - 1) : (oi - 1);
        size_t chunk_off = chunk_offsets[i];
        size_t c_len = chunk_sizes[i];
        ByteVec chunk_out;
        size_t out_sz = 0;
        bool ok = false;
        uint8_t prop_byte = 0xFF;

        int best_lc = lc, best_lp = lp, best_pb = pb;
        bool use_bsc_chunk = false;
        bool incomp_chunk = false;

        if (g_comp_level < 9 && c_len >= (g_fast_mode ? (1ULL * 1024 * 1024) : (4ULL * 1024 * 1024))) {
            // Fast 3-slice Shannon entropy screen with early exit on first compressible slice.
            constexpr size_t ESL = 4096;
            const size_t eoffs[3] = { c_len * 20 / 100, c_len * 50 / 100, c_len * 80 / 100 };
            int hi_slices = 0;
            int very_hi_slices = 0;
            for (int es = 0; es < 3; ++es) {
                size_t eo = std::min(eoffs[es], c_len - ESL);
                uint32_t freq[256] = {0};
                const uint8_t* ep = src + chunk_off + eo;
                for (size_t k = 0; k < ESL; ++k) ++freq[ep[k]];
                int uniq = 0;
                double ent = 0.0;
                for (int b = 0; b < 256; ++b) {
                    if (freq[b]) {
                        ++uniq;
                        double p = static_cast<double>(freq[b]) * (1.0 / static_cast<double>(ESL));
                        ent -= p * std::log2(p);
                    }
                }
                if (uniq >= 253 && ent > 7.95) {
                    ++very_hi_slices;
                    ++hi_slices;
                } else if (uniq >= 250 && ent > 7.93) {
                    ++hi_slices;
                } else {
                    break;
                }
            }
            if (hi_slices == 3 || very_hi_slices >= 2) {
                incomp_chunk = true;
            }
        }

        if (!g_fast_mode && !incomp_chunk && c_len >= 2ULL * 1024 * 1024) {
            constexpr size_t SL = 32768;
            constexpr size_t SAMPLE_SZ = SL * 3;
            uint8_t sample_buf[SAMPLE_SZ];
            const size_t offs[3] = { c_len * 15 / 100, c_len * 50 / 100, c_len * 85 / 100 };
            for (int s = 0; s < 3; ++s) {
                size_t so = std::min(offs[s], c_len - SL);
                std::memcpy(sample_buf + s * SL, src + chunk_off + so, SL);
            }

            const bool custom_ctx = (lc != 3 || lp != 0 || pb != 2);
            const int kCtx[8][3] = {
                {lc, lp, pb},
                {3, 0, 2},
                {1, 2, 2},
                {0, 2, 2},
                {1, 1, 1},
                {4, 0, 0},
                {2, 2, 2},
                {3, 1, 1},
            };
            uint32_t cnt4[4][16] = {};
            uint32_t cnt2[2][256] = {};
            for (size_t si = 0; si + 4 <= SAMPLE_SZ; si += 4) {
                cnt4[0][sample_buf[si + 0] >> 4]++;
                cnt4[1][sample_buf[si + 1] >> 4]++;
                cnt4[2][sample_buf[si + 2] >> 4]++;
                cnt4[3][sample_buf[si + 3] >> 4]++;
                cnt2[0][sample_buf[si + 0]]++;
                cnt2[1][sample_buf[si + 1]]++;
                cnt2[0][sample_buf[si + 2]]++;
                cnt2[1][sample_buf[si + 3]]++;
            }
            size_t l1_4 = 0;
            for (int b = 0; b < 16; ++b) {
                l1_4 += static_cast<size_t>(std::abs(static_cast<int>(cnt4[0][b]) - static_cast<int>(cnt4[2][b])));
                l1_4 += static_cast<size_t>(std::abs(static_cast<int>(cnt4[1][b]) - static_cast<int>(cnt4[3][b])));
                l1_4 += static_cast<size_t>(std::abs(static_cast<int>(cnt4[0][b]) - static_cast<int>(cnt4[1][b])));
            }
            size_t l1_2 = 0;
            for (int b = 0; b < 256; ++b) {
                l1_2 += static_cast<size_t>(std::abs(static_cast<int>(cnt2[0][b]) - static_cast<int>(cnt2[1][b])));
            }
            const bool try_mod4 = (l1_4 * 100ULL >= SAMPLE_SZ * 10ULL);
            const bool try_mod2 = (l1_2 * 100ULL >= SAMPLE_SZ * 10ULL);
            const bool try_text_ctx = (!try_mod4 && !try_mod2);
            const bool run_ctx[8] = { custom_ctx, true, try_mod4, try_mod4, try_mod2, try_text_ctx, try_mod4, try_mod2 };
            const int first_ci = custom_ctx ? 0 : 1;

            size_t best_lz_sz = SAMPLE_SZ + 1024;
            uint8_t probe_out[SAMPLE_SZ + LIBBSC_HEADER_SIZE + 128];

            bsc_init_once();
            int bsc_r = 0;
            if (c_len <= 64ULL * 1024 * 1024) {
                bsc_r = bsc_compress(sample_buf, probe_out, static_cast<int>(SAMPLE_SZ), 15, 72, LIBBSC_BLOCKSORTER_ST4, LIBBSC_CODER_QLFC_FAST, LIBBSC_FEATURE_FASTMODE);
            }

            for (int ci = 0; ci < 8; ++ci) {
                if (!run_ctx[ci]) continue;
                CLzmaEncProps p;
                LzmaEncProps_Init(&p);
                p.level = 1;
                p.dictSize = 128 * 1024;
                p.fb = 16;
                p.btMode = 0;
                p.mc = 8;
                p.lc = kCtx[ci][0];
                p.lp = kCtx[ci][1];
                p.pb = kCtx[ci][2];
                p.numHashBytes = 4;
                p.writeEndMark = 0;
                p.numThreads = 1;
                SizeT dl = SAMPLE_SZ + 128;
                Byte pe[5];
                SizeT ps = 5;
                if (LzmaEncode(probe_out, &dl, sample_buf, SAMPLE_SZ, &p, pe, &ps, 0, NULL, &g_Alloc, &g_Alloc) == SZ_OK) {
                    if (static_cast<size_t>(dl) < best_lz_sz) {
                        best_lz_sz = static_cast<size_t>(dl);
                        best_lc = kCtx[ci][0];
                        best_lp = kCtx[ci][1];
                        best_pb = kCtx[ci][2];
                    }
                }
                const size_t incomp_num = (g_comp_level < 7) ? 990ULL : 994ULL;
                if (ci == first_ci && g_comp_level < 9 && best_lz_sz >= SAMPLE_SZ * incomp_num / 1000ULL && (bsc_r <= 0 || static_cast<size_t>(bsc_r) >= SAMPLE_SZ * incomp_num / 1000ULL)) {
                    incomp_chunk = true;
                    break;
                }
            }

            const size_t bsc_thresh = (len > 128ULL * 1024 * 1024)
                ? ((g_comp_level >= 9) ? 94ULL : 94ULL)
                : ((g_comp_level >= 9) ? 96ULL : 97ULL);
            const size_t incomp_num = (g_comp_level < 7) ? 990ULL : 994ULL;
            if (!incomp_chunk && g_comp_level < 9 && best_lz_sz >= SAMPLE_SZ * incomp_num / 1000ULL && (bsc_r <= 0 || static_cast<size_t>(bsc_r) >= SAMPLE_SZ * incomp_num / 1000ULL)) {
                incomp_chunk = true;
            } else if (!incomp_chunk && bsc_r > 0 && static_cast<size_t>(bsc_r) * 100ULL <= best_lz_sz * bsc_thresh) {
                use_bsc_chunk = true;
            }
        }

        if (use_bsc_chunk && c_len <= 64ULL * 1024 * 1024) {
            bsc_init_once();
            size_t cap = c_len + LIBBSC_HEADER_SIZE + 64;
            chunk_out.resize(single_hdr_prefix + cap);
            int coder = (g_comp_level >= 9) ? LIBBSC_CODER_QLFC_ADAPTIVE : LIBBSC_CODER_QLFC_STATIC;
            int lzp_h = (g_comp_level >= 9) ? 17 : 16;
            int lzp_m = (g_comp_level >= 9) ? 32 : 48;
            int bsc_feat = (outer_threads == 1 && target_t > 1 && !nested)
                ? (LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING)
                : LIBBSC_FEATURE_FASTMODE;
            int bres = bsc_compress(src + chunk_off, chunk_out.data() + single_hdr_prefix, static_cast<int>(c_len), lzp_h, lzp_m, LIBBSC_BLOCKSORTER_BWT, coder, bsc_feat);
            if (bres > 0 && static_cast<size_t>(bres) < c_len) {
                out_sz = static_cast<size_t>(bres);
                chunk_out.resize(single_hdr_prefix + out_sz);
                prop_byte = 0xFE;
                ok = true;
            } else {
                ByteVec().swap(chunk_out);
            }
        }

        struct Lzma2ProgressCb {
            ICompressProgress vt;
            uint64_t last_in;
            uint64_t last_out;
            uint64_t reported_comp;
            uint64_t min_step;
            double scale;
            static SRes OnProgress(const ICompressProgress* p, UInt64 inSize, UInt64 outSize) {
                Lzma2ProgressCb* self = reinterpret_cast<Lzma2ProgressCb*>(const_cast<ICompressProgress*>(p));
                if (inSize > self->last_in) {
                    uint64_t delta = inSize - self->last_in;
                    if (delta >= self->min_step) {
                        self->last_in = inSize;
                        uint64_t out_delta = 0;
                        if (outSize != static_cast<UInt64>(-1) && outSize > self->last_out) {
                            out_delta = outSize - self->last_out;
                            self->last_out = outSize;
                            self->reported_comp += out_delta;
                        }
                        emit_chunk_progress(static_cast<size_t>(delta), self->scale, static_cast<size_t>(out_delta));
                    }
                }
                return SZ_OK;
            }
        };
        uint64_t prog_step = std::min<uint64_t>(8ULL << 20, std::max<uint64_t>(1ULL << 20, static_cast<uint64_t>(c_len) / 20ULL));
        Lzma2ProgressCb lz_prog{{&Lzma2ProgressCb::OnProgress}, 0, 0, 0, prog_step, prog_scale};

        struct VecSeqOutStream {
            ISeqOutStream vt;
            ByteVec buf;
            size_t limit;
            bool overflowed;
            static size_t Write(ISeqOutStreamPtr p, const void* data, size_t size) {
                auto* self = reinterpret_cast<VecSeqOutStream*>(const_cast<ISeqOutStream*>(p));
                const size_t old_sz = self->buf.size();
                if (self->overflowed || old_sz >= self->limit || size >= self->limit - old_sz) {
                    self->overflowed = true;
                    return 0;
                }
                if (size > 0) {
                    if (self->buf.capacity() - old_sz < size) {
                        size_t new_cap = std::min(self->limit, std::max(self->buf.capacity() * 2, old_sz + size));
                        self->buf.reserve(new_cap);
                    }
                    self->buf.resize(old_sz + size);
                    std::memcpy(self->buf.data() + old_sz, data, size);
                }
                return size;
            }
        };

        if (!ok && !incomp_chunk) {
            int chunk_threads = inner_threads;
            struct ExtraSlotGuard {
                bool held = false;
                ~ExtraSlotGuard() {
                    if (held) SharedChunkPool::instance().release_extra_slot();
                }
            } extra_slot_guard;
            const bool allow_l9_chunk_2t = (g_comp_level >= 9);
            const bool allow_chunk_2t = (!g_fast_mode && g_comp_level >= 9)
                ? allow_l9_chunk_2t
                : (dict_mb <= 32 || c_len <= (16ULL << 20));
            if (!g_fast_mode && g_comp_level >= 5 && c_len >= (1ULL << 20) && chunk_threads == 1 && allow_chunk_2t) {
                if (SharedChunkPool::instance().try_acquire_extra_slot()) {
                    extra_slot_guard.held = true;
                    chunk_threads = 2;
                }
            }
            CLzma2EncHandle enc = Lzma2Enc_Create(&g_Alloc, &g_BigAlloc);
            if (enc) {
                CLzma2EncProps props;
                Lzma2EncProps_Init(&props);
                props.lzmaProps.level = level;
                props.lzmaProps.lc = best_lc;
                props.lzmaProps.lp = best_lp;
                props.lzmaProps.pb = best_pb;
                props.lzmaProps.dictSize = std::min<uint32_t>((uint32_t)dict_mb * 1024U * 1024U, std::max<uint32_t>(4096U, (uint32_t)c_len));
                props.lzmaProps.fb = fb;
                props.lzmaProps.btMode = g_fast_mode ? 0 : 1;
                props.lzmaProps.numHashBytes = 4;
                props.lzmaProps.mc = mc;
                props.lzmaProps.writeEndMark = 0;
                props.lzmaProps.numThreads = chunk_threads;
                props.blockSize = LZMA2_ENC_PROPS_BLOCK_SIZE_SOLID;
                props.numBlockThreads_Max = 1;
                props.numTotalThreads = chunk_threads;
                if (g_comp_level >= 9 && !g_fast_mode && !nested && num_chunks <= 2 &&
                    c_len >= (72ULL << 20) && target_t >= 4 && outer_threads * 2 < target_t) {
                    int max_bt = (c_len >= (128ULL << 20)) ? 3 : 2;
                    int bt = std::min(max_bt, std::max(1, target_t / (outer_threads * 2)));
                    uint64_t blk_sz = std::max<uint64_t>(36ULL << 20, (c_len + static_cast<size_t>(bt) - 1) / static_cast<size_t>(bt));
                    uint32_t blk_dict = std::min<uint32_t>(props.lzmaProps.dictSize, static_cast<uint32_t>(blk_sz));
                    uint64_t est_bt = static_cast<uint64_t>(blk_dict) * 10ULL + 32ULL * 1024 * 1024;
                    int ram_bt = std::max(1, static_cast<int>(compute_ram_budget() / std::max<uint64_t>(1ULL, est_bt)));
                    bt = std::min(bt, ram_bt);
                    if (bt >= 2 && blk_sz < c_len) {
                        props.lzmaProps.dictSize = blk_dict;
                        props.blockSize = blk_sz;
                        props.numBlockThreads_Max = bt;
                        props.numTotalThreads = std::min(target_t, bt * 2);
                    }
                }
                if (Lzma2Enc_SetProps(enc, &props) == SZ_OK) {
                    Lzma2Enc_SetDataSize(enc, (UInt64)c_len);
                    prop_byte = Lzma2Enc_WriteProperties(enc);
                    VecSeqOutStream vstream{{&VecSeqOutStream::Write}, {}, single_hdr_prefix + c_len, false};
                    vstream.buf.reserve(single_hdr_prefix + std::min<size_t>(c_len / 2 + 4096, c_len));
                    if (single_hdr_prefix > 0) vstream.buf.resize(single_hdr_prefix, 0);
                    SRes res = Lzma2Enc_Encode2(enc, &vstream.vt, NULL, NULL, NULL, src + chunk_off, c_len, &lz_prog.vt);
                    if (res == SZ_OK && !vstream.overflowed && vstream.buf.size() < single_hdr_prefix + c_len) {
                        out_sz = vstream.buf.size() - single_hdr_prefix;
                        chunk_out = std::move(vstream.buf);
                        ok = true;
                    }
                }
                Lzma2Enc_Destroy(enc);
            }
        }
        if (ok) {
            comp_sizes[i] = out_sz;
            prop_bytes[i] = prop_byte;
            comp_chunks[i] = std::move(chunk_out);
        } else {
            comp_sizes[i] = c_len;
            prop_bytes[i] = 0xFF;
            ByteVec().swap(comp_chunks[i]);
        }
        size_t rem_in = (c_len > lz_prog.last_in) ? (c_len - static_cast<size_t>(lz_prog.last_in)) : 0;
        size_t final_c = comp_sizes[i];
        size_t rem_comp = (final_c > lz_prog.reported_comp) ? (final_c - static_cast<size_t>(lz_prog.reported_comp)) : 0;
        emit_chunk_progress(rem_in, prog_scale, rem_comp);
    });

    if (num_chunks == 1 && prop_bytes[0] != 0xFF) {
        ByteVec container = std::move(comp_chunks[0]);
        uint8_t* ptr = container.data();
        std::memcpy(ptr, "PLZ2", 4);
        uint64_t orig_size = static_cast<uint64_t>(len);
        std::memcpy(ptr + 4, &orig_size, 8);
        uint32_t n_u32 = 1U;
        std::memcpy(ptr + 12, &n_u32, 4);
        uint32_t r_l = static_cast<uint32_t>(chunk_sizes[0]);
        uint32_t c_l = static_cast<uint32_t>(comp_sizes[0]);
        std::memcpy(ptr + 16, &r_l, 4);
        std::memcpy(ptr + 20, &c_l, 4);
        ptr[24] = prop_bytes[0];
        return container;
    }

    size_t total_header_size = 16 + (size_t)num_chunks * 9;
    size_t total_payload_size = 0;
    for (int i = 0; i < num_chunks; ++i) total_payload_size += comp_sizes[i];

    ByteVec container(total_header_size + total_payload_size);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "PLZ2", 4); ptr += 4;
    uint64_t orig_size = (uint64_t)len;
    std::memcpy(ptr, &orig_size, 8); ptr += 8;
    uint32_t n_u32 = (uint32_t)num_chunks;
    std::memcpy(ptr, &n_u32, 4); ptr += 4;
    for (int i = 0; i < num_chunks; ++i) {
        uint32_t r_l = (uint32_t)chunk_sizes[i];
        uint32_t c_l = (uint32_t)comp_sizes[i];
        std::memcpy(ptr, &r_l, 4); ptr += 4;
        std::memcpy(ptr, &c_l, 4); ptr += 4;
        *ptr++ = prop_bytes[i];
    }
    for (int i = 0; i < num_chunks; ++i) {
        if (prop_bytes[i] == 0xFF) {
            if (comp_sizes[i] > 0) std::memcpy(ptr, src + chunk_offsets[i], comp_sizes[i]);
        } else {
            if (comp_sizes[i] > 0) std::memcpy(ptr, comp_chunks[i].data() + single_hdr_prefix, comp_sizes[i]);
            ByteVec().swap(comp_chunks[i]);
        }
        ptr += comp_sizes[i];
    }
    return container;
}

// Fast parallel LZMA2 for BUCKET_STORE media streams (HC4/L1 at L5, BT4/L5 at L9, 16 MiB chunks).
inline ByteVec lzma2_media_compress(const uint8_t* src, size_t len, bool ultra, double prog_scale = 1.0) {
    if (len == 0) {
        ByteVec header(16, 0);
        std::memcpy(header.data(), "PLZ2", 4);
        return header;
    }
    const int max_t = worker_thread_limit();
    const size_t target_chunk = 16ULL * 1024 * 1024;
    int num_chunks = std::max(1, static_cast<int>((len + target_chunk - 1) / target_chunk));
    if (num_chunks == 1 && len >= 4ULL * 1024 * 1024 && max_t >= 2) {
        num_chunks = std::min(max_t, 4);
    }

    std::vector<size_t> chunk_sizes(num_chunks), chunk_offsets(num_chunks);
    size_t base_chunk = len / num_chunks, rem = len % num_chunks, cur_off = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base_chunk + (i < static_cast<int>(rem) ? 1 : 0);
        chunk_offsets[i] = cur_off;
        cur_off += chunk_sizes[i];
    }

    std::vector<ByteVec> comp_chunks(num_chunks);
    std::vector<size_t> comp_sizes(num_chunks, 0);
    std::vector<uint8_t> prop_bytes(num_chunks, 0xFF);
    const size_t single_hdr_prefix = (num_chunks == 1) ? 25ULL : 0ULL;
    const uint64_t est_media_worker = (ultra ? (8ULL << 20) : (4ULL << 20)) * 8ULL + (16ULL << 20);

    // Pre-screen chunks with ultra-fast 3-slice Shannon entropy check so all-incompressible
    // media streams return raw PLZ2 in <1 ms without queuing behind heavy jobs in SharedChunkPool.
    std::vector<uint8_t> pre_incomp(num_chunks, 0);
    bool incomp_all = true;
    for (int i = 0; i < num_chunks; ++i) {
        size_t c_len = chunk_sizes[i];
        if (c_len < 2ULL * 1024 * 1024) {
            incomp_all = false;
            continue;
        }
        size_t chunk_off = chunk_offsets[i];
        constexpr size_t ESL = 4096;
        const size_t eoffs[3] = { c_len * 20 / 100, c_len * 50 / 100, c_len * 80 / 100 };
        int hi_slices = 0;
        int very_hi_slices = 0;
        for (int es = 0; es < 3; ++es) {
            size_t eo = std::min(eoffs[es], c_len - ESL);
            uint32_t freq[256] = {0};
            const uint8_t* ep = src + chunk_off + eo;
            for (size_t k = 0; k < ESL; ++k) ++freq[ep[k]];
            int uniq = 0;
            double ent = 0.0;
            for (int b = 0; b < 256; ++b) {
                if (freq[b]) {
                    ++uniq;
                    double p = static_cast<double>(freq[b]) * (1.0 / static_cast<double>(ESL));
                    ent -= p * std::log2(p);
                }
            }
            if (uniq >= 253 && ent > 7.95) {
                ++very_hi_slices;
                ++hi_slices;
            } else if (uniq >= 250 && ent > 7.93) {
                ++hi_slices;
            }
        }
        if (hi_slices == 3 || very_hi_slices >= 2) {
            pre_incomp[i] = 1;
        } else {
            incomp_all = false;
        }
    }
    if (incomp_all) {
        size_t total_header_size = 16 + static_cast<size_t>(num_chunks) * 9;
        ByteVec container(total_header_size + len);
        uint8_t* ptr = container.data();
        std::memcpy(ptr, "PLZ2", 4); ptr += 4;
        uint64_t orig_size = static_cast<uint64_t>(len);
        std::memcpy(ptr, &orig_size, 8); ptr += 8;
        uint32_t n_u32 = static_cast<uint32_t>(num_chunks);
        std::memcpy(ptr, &n_u32, 4); ptr += 4;
        for (int i = 0; i < num_chunks; ++i) {
            uint32_t r_l = static_cast<uint32_t>(chunk_sizes[i]);
            std::memcpy(ptr, &r_l, 4); ptr += 4;
            std::memcpy(ptr, &r_l, 4); ptr += 4;
            *ptr++ = 0xFF;
        }
        if (len > 0) std::memcpy(ptr, src, len);
        emit_chunk_progress(len, prog_scale, len);
        return container;
    }

    SharedChunkPool::instance().parallel_for(num_chunks, std::min(num_chunks, global_thread_limit()), 1, est_media_worker, [&](int i) {
        size_t chunk_off = chunk_offsets[i];
        size_t c_len = chunk_sizes[i];
        ByteVec chunk_out;
        size_t out_sz = 0;
        bool ok = false;
        uint8_t prop_byte = 0xFF;

        struct Lzma2MediaProgCb {
            ICompressProgress vt;
            uint64_t last_in;
            uint64_t last_out;
            uint64_t reported_comp;
            uint64_t min_step;
            double scale;
            static SRes OnProgress(const ICompressProgress* p, UInt64 inSize, UInt64 outSize) {
                Lzma2MediaProgCb* self = reinterpret_cast<Lzma2MediaProgCb*>(const_cast<ICompressProgress*>(p));
                if (inSize > self->last_in) {
                    uint64_t delta = inSize - self->last_in;
                    if (delta >= self->min_step) {
                        self->last_in = inSize;
                        uint64_t out_delta = 0;
                        if (outSize != static_cast<UInt64>(-1) && outSize > self->last_out) {
                            out_delta = outSize - self->last_out;
                            self->last_out = outSize;
                            self->reported_comp += out_delta;
                        }
                        emit_chunk_progress(static_cast<size_t>(delta), self->scale, static_cast<size_t>(out_delta));
                    }
                }
                return SZ_OK;
            }
        };
        uint64_t mprog_step = std::min<uint64_t>(8ULL << 20, std::max<uint64_t>(1ULL << 20, static_cast<uint64_t>(c_len) / 20ULL));
        Lzma2MediaProgCb lz_prog{{&Lzma2MediaProgCb::OnProgress}, 0, 0, 0, mprog_step, prog_scale};

        bool incomp_media = (pre_incomp[i] != 0);
        bool marginal_media = false;
        if (!incomp_media && c_len >= 2ULL * 1024 * 1024) {
            constexpr size_t SL = 32768;
            constexpr size_t SAMPLE_SZ = SL * 5;
            uint8_t sample_buf[SAMPLE_SZ];
            const size_t offs[5] = { c_len * 10 / 100, c_len * 30 / 100, c_len * 50 / 100, c_len * 70 / 100, c_len * 90 / 100 };
            for (int s = 0; s < 5; ++s) {
                size_t so = std::min(offs[s], c_len - SL);
                std::memcpy(sample_buf + s * SL, src + chunk_off + so, SL);
            }
            CLzmaEncProps mp;
            LzmaEncProps_Init(&mp);
            mp.level = 1;
            mp.dictSize = 128 * 1024;
            mp.fb = 16;
            mp.btMode = 0;
            mp.numHashBytes = 4;
            mp.mc = 8;
            mp.writeEndMark = 0;
            mp.numThreads = 1;
            SizeT dl = SAMPLE_SZ + 128;
            uint8_t probe_out[SAMPLE_SZ + 128];
            Byte pe[5];
            SizeT ps = 5;
            if (LzmaEncode(probe_out, &dl, sample_buf, SAMPLE_SZ, &mp, pe, &ps, 0, NULL, &g_Alloc, &g_Alloc) == SZ_OK) {
                if (static_cast<size_t>(dl) >= SAMPLE_SZ * 985ULL / 1000ULL) {
                    incomp_media = true;
                } else if (static_cast<size_t>(dl) >= SAMPLE_SZ * 900ULL / 1000ULL) {
                    marginal_media = true;
                }
            }
        }

        struct MediaVecOut {
            ISeqOutStream vt;
            ByteVec buf;
            size_t limit;
            bool overflowed;
            static size_t Write(ISeqOutStreamPtr p, const void* data, size_t size) {
                auto* self = reinterpret_cast<MediaVecOut*>(const_cast<ISeqOutStream*>(p));
                const size_t old_sz = self->buf.size();
                if (self->overflowed || old_sz >= self->limit || size >= self->limit - old_sz) {
                    self->overflowed = true;
                    return 0;
                }
                if (size > 0) {
                    if (self->buf.capacity() - old_sz < size) {
                        size_t new_cap = std::min(self->limit, std::max(self->buf.capacity() * 2, old_sz + size));
                        self->buf.reserve(new_cap);
                    }
                    self->buf.resize(old_sz + size);
                    std::memcpy(self->buf.data() + old_sz, data, size);
                }
                return size;
            }
        };

        CLzma2EncHandle enc = incomp_media ? nullptr : Lzma2Enc_Create(&g_Alloc, &g_BigAlloc);
        if (enc) {
            CLzma2EncProps props;
            Lzma2EncProps_Init(&props);
            const bool use_fast_media = (!ultra || marginal_media);
            props.lzmaProps.level = use_fast_media ? (ultra ? 4 : 1) : 5;
            props.lzmaProps.lc = 3;
            props.lzmaProps.lp = 0;
            props.lzmaProps.pb = 2;
            props.lzmaProps.dictSize = std::min<uint32_t>(use_fast_media ? (4U * 1024U * 1024U) : (8U * 1024U * 1024U), std::max<uint32_t>(4096U, static_cast<uint32_t>(c_len)));
            props.lzmaProps.fb = use_fast_media ? 16 : 32;
            props.lzmaProps.btMode = 0;
            props.lzmaProps.numHashBytes = 4;
            props.lzmaProps.mc = use_fast_media ? (ultra ? 12 : 8) : 32;
            props.lzmaProps.writeEndMark = 0;
            props.lzmaProps.numThreads = 1;
            props.blockSize = LZMA2_ENC_PROPS_BLOCK_SIZE_SOLID;
            props.numBlockThreads_Max = 1;
            props.numTotalThreads = 1;
            if (Lzma2Enc_SetProps(enc, &props) == SZ_OK) {
                Lzma2Enc_SetDataSize(enc, static_cast<UInt64>(c_len));
                prop_byte = Lzma2Enc_WriteProperties(enc);
                MediaVecOut vstream{{&MediaVecOut::Write}, {}, single_hdr_prefix + c_len, false};
                vstream.buf.reserve(single_hdr_prefix + std::min<size_t>(c_len / 8 + 4096, 2ULL * 1024 * 1024));
                if (single_hdr_prefix > 0) vstream.buf.resize(single_hdr_prefix, 0);
                SRes res = Lzma2Enc_Encode2(enc, &vstream.vt, NULL, NULL, NULL, src + chunk_off, c_len, &lz_prog.vt);
                if (res == SZ_OK && !vstream.overflowed && vstream.buf.size() < single_hdr_prefix + c_len) {
                    out_sz = vstream.buf.size() - single_hdr_prefix;
                    chunk_out = std::move(vstream.buf);
                    ok = true;
                }
            }
            Lzma2Enc_Destroy(enc);
        }
        if (ok) {
            comp_sizes[i] = out_sz;
            prop_bytes[i] = prop_byte;
            comp_chunks[i] = std::move(chunk_out);
        } else {
            comp_sizes[i] = c_len;
            prop_bytes[i] = 0xFF;
            ByteVec().swap(comp_chunks[i]);
        }
        size_t rem_in = (c_len > lz_prog.last_in) ? (c_len - static_cast<size_t>(lz_prog.last_in)) : 0;
        size_t final_c = comp_sizes[i];
        size_t rem_comp = (final_c > lz_prog.reported_comp) ? (final_c - static_cast<size_t>(lz_prog.reported_comp)) : 0;
        emit_chunk_progress(rem_in, prog_scale, rem_comp);
    });

    if (num_chunks == 1 && prop_bytes[0] != 0xFF) {
        ByteVec container = std::move(comp_chunks[0]);
        uint8_t* ptr = container.data();
        std::memcpy(ptr, "PLZ2", 4);
        uint64_t orig_size = static_cast<uint64_t>(len);
        std::memcpy(ptr + 4, &orig_size, 8);
        uint32_t n_u32 = 1U;
        std::memcpy(ptr + 12, &n_u32, 4);
        uint32_t r_l = static_cast<uint32_t>(chunk_sizes[0]);
        uint32_t c_l = static_cast<uint32_t>(comp_sizes[0]);
        std::memcpy(ptr + 16, &r_l, 4);
        std::memcpy(ptr + 20, &c_l, 4);
        ptr[24] = prop_bytes[0];
        return container;
    }

    size_t total_header_size = 16 + static_cast<size_t>(num_chunks) * 9;
    size_t total_payload_size = 0;
    for (int i = 0; i < num_chunks; ++i) total_payload_size += comp_sizes[i];

    ByteVec container(total_header_size + total_payload_size);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "PLZ2", 4); ptr += 4;
    uint64_t orig_size = static_cast<uint64_t>(len);
    std::memcpy(ptr, &orig_size, 8); ptr += 8;
    uint32_t n_u32 = static_cast<uint32_t>(num_chunks);
    std::memcpy(ptr, &n_u32, 4); ptr += 4;
    for (int i = 0; i < num_chunks; ++i) {
        uint32_t r_l = static_cast<uint32_t>(chunk_sizes[i]);
        uint32_t c_l = static_cast<uint32_t>(comp_sizes[i]);
        std::memcpy(ptr, &r_l, 4); ptr += 4;
        std::memcpy(ptr, &c_l, 4); ptr += 4;
        *ptr++ = prop_bytes[i];
    }
    for (int i = 0; i < num_chunks; ++i) {
        if (prop_bytes[i] == 0xFF) {
            if (comp_sizes[i] > 0) std::memcpy(ptr, src + chunk_offsets[i], comp_sizes[i]);
        } else {
            if (comp_sizes[i] > 0) std::memcpy(ptr, comp_chunks[i].data() + single_hdr_prefix, comp_sizes[i]);
            ByteVec().swap(comp_chunks[i]);
        }
        ptr += comp_sizes[i];
    }
    return container;
}

struct Lzma2DecProbSlot {
    CLzma2Dec dec;
    bool inited = false;
    uint8_t last_prop = 0xFF;
};

struct Lzma2DecProbPool {
    static constexpr int kSlots = 16;
    std::atomic<uint32_t> in_use{0};
    Lzma2DecProbSlot slots[kSlots];

    Lzma2DecProbPool() {
        for (int i = 0; i < kSlots; ++i) {
            Lzma2Dec_Construct(&slots[i].dec);
        }
    }

    static Lzma2DecProbPool& instance() {
        static Lzma2DecProbPool* pool = new Lzma2DecProbPool();
        return *pool;
    }

    int acquire() {
        for (int i = 0; i < kSlots; ++i) {
            uint32_t bit = 1u << i;
            if ((in_use.fetch_or(bit, std::memory_order_acquire) & bit) == 0) {
                return i;
            }
        }
        return -1;
    }

    void release(int idx) {
        if (idx >= 0 && idx < kSlots) {
            in_use.fetch_and(~(1u << idx), std::memory_order_release);
        }
    }
};

struct Lzma2DecProbGuard {
    int idx = -1;
    Lzma2DecProbSlot fallback{};
    Lzma2DecProbSlot* slot = nullptr;

    Lzma2DecProbGuard() {
        idx = Lzma2DecProbPool::instance().acquire();
        if (idx >= 0) {
            slot = &Lzma2DecProbPool::instance().slots[idx];
        } else {
            Lzma2Dec_Construct(&fallback.dec);
            slot = &fallback;
        }
    }

    ~Lzma2DecProbGuard() {
        if (idx >= 0) {
            Lzma2DecProbPool::instance().release(idx);
        } else if (fallback.inited) {
            Lzma2Dec_Free(&fallback.dec, &g_Alloc);
        }
    }

    Lzma2DecProbGuard(const Lzma2DecProbGuard&) = delete;
    Lzma2DecProbGuard& operator=(const Lzma2DecProbGuard&) = delete;
};

inline ByteVec lzma2_parallel_decompress(const uint8_t* src, size_t len) {
    if (len < 16) throw std::runtime_error("Invalid LZMA2 container: too short");
    if (std::memcmp(src, "PLZ2", 4) != 0) throw std::runtime_error("Invalid LZMA2 container magic");
    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);
    uint32_t num_chunks = 0;
    std::memcpy(&num_chunks, src + 12, 4);
    if (orig_size == 0) return ByteVec();

    size_t header_size = 16 + (size_t)num_chunks * 9;
    if (len < header_size) throw std::runtime_error("Invalid LZMA2 container header size");

    if (num_chunks == 1) {
        uint32_t r_len = 0, c_len = 0;
        const uint8_t* meta = src + 16;
        std::memcpy(&r_len, meta, 4);
        std::memcpy(&c_len, meta + 4, 4);
        uint8_t prop = meta[8];
        if (r_len != orig_size || header_size + c_len > len) {
            throw std::runtime_error("Invalid LZMA2 single-chunk container");
        }
        const uint8_t* c_src = src + header_size;
        ByteVec out(orig_size);
        if (prop == 0xFF) {
            if (c_len != r_len) throw std::runtime_error("Invalid LZMA2 store chunk");
            std::memcpy(out.data(), c_src, r_len);
            return out;
        }
        if (prop == 0xFE) {
            bsc_init_once();
            int d_threads = decode_thread_limit();
            int bfeat = (!omp_in_parallel() && g_tl_pool_depth == 0 && d_threads > 1)
                ? (LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING)
                : LIBBSC_FEATURE_FASTMODE;
            if (bsc_decompress(c_src, static_cast<int>(c_len), out.data(), static_cast<int>(r_len), bfeat) != LIBBSC_NO_ERROR) {
                throw std::runtime_error("LZMA2 single-chunk BSC decompression failed");
            }
            return out;
        }
        Lzma2DecProbGuard tl_guard;
        auto& tl = *tl_guard.slot;
        SRes res = SZ_OK;
        if (!tl.inited || tl.last_prop != prop) {
            res = Lzma2Dec_AllocateProbs(&tl.dec, prop, &g_Alloc);
            if (res == SZ_OK) { tl.inited = true; tl.last_prop = prop; }
        }
        if (res != SZ_OK) throw std::runtime_error("LZMA2 single-chunk alloc failed");
        tl.dec.decoder.dic = out.data();
        tl.dec.decoder.dicBufSize = r_len;
        Lzma2Dec_Init(&tl.dec);
        SizeT src_len_lz = c_len;
        ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
        res = Lzma2Dec_DecodeToDic(&tl.dec, r_len, c_src, &src_len_lz, LZMA_FINISH_END, &status);
        tl.dec.decoder.dic = nullptr;
        tl.dec.decoder.dicBufSize = 0;
        if (res != SZ_OK || tl.dec.decoder.dicPos != r_len) {
            throw std::runtime_error("LZMA2 single-chunk decompression failed");
        }
        return out;
    }

    std::vector<uint32_t> raw_lens(num_chunks), comp_lens(num_chunks);
    std::vector<uint8_t> props(num_chunks);
    std::vector<size_t> payload_offsets(num_chunks), raw_offsets(num_chunks);
    const uint8_t* meta = src + 16;
    size_t cp = 0, cr = 0;
    for (uint32_t i = 0; i < num_chunks; ++i) {
        std::memcpy(&raw_lens[i], meta, 4); meta += 4;
        std::memcpy(&comp_lens[i], meta, 4); meta += 4;
        props[i] = *meta++;
        payload_offsets[i] = cp;
        raw_offsets[i] = cr;
        cp += comp_lens[i];
        cr += raw_lens[i];
    }
    if (cr != orig_size) throw std::runtime_error("Invalid LZMA2 container size sum");
    if (header_size + cp > len) throw std::runtime_error("Invalid LZMA2 container payload truncated");
    const uint8_t* payload_ptr = src + header_size;

    std::vector<int> order(num_chunks);
    for (int i = 0; i < (int)num_chunks; ++i) order[i] = i;
    if (num_chunks > 1) {
        std::sort(order.begin(), order.end(), [&](int a, int b) { return comp_lens[a] > comp_lens[b]; });
    }

    ByteVec out(orig_size);
    std::atomic<bool> failed{false};
    int d_threads = decode_thread_limit();
    const bool allow_bsc_mt = (num_chunks == 1 && !omp_in_parallel() && g_tl_pool_depth == 0 && d_threads > 1);
    SharedChunkPool::instance().parallel_for(static_cast<int>(num_chunks), d_threads, 1, 0ULL, [&](int oi) {
        int i = order[oi];
        if (failed.load(std::memory_order_relaxed)) return;
        uint8_t* dst = out.data() + raw_offsets[i];
        const uint8_t* c_src = payload_ptr + payload_offsets[i];
        size_t c_len = comp_lens[i];
        size_t r_len = raw_lens[i];
        if (props[i] == 0xFF) {
            if (c_len != r_len) { failed = true; return; }
            std::memcpy(dst, c_src, r_len);
        } else if (props[i] == 0xFE) {
            bsc_init_once();
            int bfeat = allow_bsc_mt
                ? (LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING)
                : LIBBSC_FEATURE_FASTMODE;
            if (bsc_decompress(c_src, static_cast<int>(c_len), dst, static_cast<int>(r_len), bfeat) != LIBBSC_NO_ERROR) {
                failed = true;
            }
        } else {
            Lzma2DecProbGuard tl_guard;
            auto& tl = *tl_guard.slot;
            SRes res = SZ_OK;
            if (!tl.inited || tl.last_prop != props[i]) {
                res = Lzma2Dec_AllocateProbs(&tl.dec, props[i], &g_Alloc);
                if (res == SZ_OK) {
                    tl.inited = true;
                    tl.last_prop = props[i];
                }
            }
            if (res == SZ_OK) {
                tl.dec.decoder.dic = dst;
                tl.dec.decoder.dicBufSize = r_len;
                Lzma2Dec_Init(&tl.dec);
                SizeT src_len_lz = c_len;
                ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
                res = Lzma2Dec_DecodeToDic(&tl.dec, r_len, c_src, &src_len_lz, LZMA_FINISH_END, &status);
                tl.dec.decoder.dic = nullptr;
                tl.dec.decoder.dicBufSize = 0;
                if (res != SZ_OK || tl.dec.decoder.dicPos != r_len) failed = true;
            } else {
                failed = true;
            }
        }
    }, static_cast<uint64_t>(orig_size));
    if (failed) throw std::runtime_error("LZMA2 parallel decompression failed");
    return out;
}

inline ByteVec lrm_lzma2_decompress(const uint8_t* src, size_t len);
inline ByteVec macho_lrm_lzma2_decompress(const uint8_t* src, size_t len);
inline ByteVec ppmd_parallel_decompress(const uint8_t* src, size_t len);

inline ByteVec lzma_auto_decompress(const uint8_t* src, size_t len) {
    if (len >= 4 && std::memcmp(src, "PMCH", 4) == 0) return macho_lrm_lzma2_decompress(src, len);
    if (len >= 4 && std::memcmp(src, "PLRM", 4) == 0) return lrm_lzma2_decompress(src, len);
    if (len >= 4 && std::memcmp(src, "PPMD", 4) == 0) return ppmd_parallel_decompress(src, len);
    if (len >= 4 && std::memcmp(src, "PLZ2", 4) == 0) return lzma2_parallel_decompress(src, len);
    if (len >= 4 && std::memcmp(src, "PBSC", 4) == 0) return bsc_parallel_decompress(src, len);
    return lzma_parallel_decompress(src, len);
}

struct PpmdMemOut {
    IByteOut vt;
    uint8_t* dst;
    size_t pos;
    size_t cap;
    bool overflow;
    static void Write(const IByteOut* p, Byte b) {
        PpmdMemOut* self = reinterpret_cast<PpmdMemOut*>(const_cast<IByteOut*>(p));
        if (self->pos < self->cap) {
            self->dst[self->pos++] = b;
        } else {
            self->overflow = true;
        }
    }
};

struct PpmdMemIn {
    IByteIn vt;
    const uint8_t* src;
    size_t pos;
    size_t len;
    static Byte Read(const IByteIn* p) {
        PpmdMemIn* self = reinterpret_cast<PpmdMemIn*>(const_cast<IByteIn*>(p));
        if (self->pos < self->len) return self->src[self->pos++];
        return 0;
    }
};

inline ByteVec ppmd_parallel_compress(const uint8_t* src, size_t len, int order = 8, uint32_t mem_mb = 16, int num_chunks_arg = 0, double prog_scale = 1.0) {
    if (len == 0) {
        ByteVec header(21, 0);
        std::memcpy(header.data(), "PPMD", 4);
        return header;
    }
    if (g_comp_level >= 9) {
        order = 12;
        mem_mb = 64;
    } else if (g_comp_level >= 7) {
        order = 10;
        mem_mb = 32;
    } else {
        order = 8;
        mem_mb = 16;
    }
    uint32_t mem_bytes = mem_mb * 1024U * 1024U;
    if (len < mem_bytes) {
        uint32_t clamped = std::max<uint32_t>(256U * 1024U, static_cast<uint32_t>(std::min<uint64_t>(mem_bytes, len * 4ULL)));
        mem_bytes = std::min(mem_bytes, clamped);
    }

    int num_chunks = num_chunks_arg;
    if (num_chunks <= 0) {
        if (len < 256ULL * 1024) {
            num_chunks = 1;
        } else if (g_comp_level >= 9) {
            size_t tc = 48ULL * 1024 * 1024;
            num_chunks = std::max(1, static_cast<int>((len + tc - 1) / tc));
        } else {
            size_t tc = 12ULL * 1024 * 1024;
            int raw_c = static_cast<int>((len + tc - 1) / tc);
            num_chunks = std::min(12, std::max(6, raw_c));
            if (len < 6ULL * 1024 * 1024) num_chunks = std::max(2, static_cast<int>((len + 1048575) / 1048576));
        }
    }
    if (num_chunks < 1) num_chunks = 1;

    std::vector<size_t> chunk_sizes(num_chunks), chunk_offsets(num_chunks);
    size_t base_chunk = len / num_chunks, rem = len % num_chunks, cur_off = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base_chunk + (i < static_cast<int>(rem) ? 1 : 0);
        chunk_offsets[i] = cur_off;
        cur_off += chunk_sizes[i];
    }

    std::vector<ChunkBuf> comp_chunks(num_chunks);
    #pragma omp parallel for schedule(dynamic, 1) if(num_chunks > 1)
    for (int i = 0; i < num_chunks; ++i) {
        size_t c_len = chunk_sizes[i];
        const uint8_t* c_src = src + chunk_offsets[i];
        std::unique_ptr<uint8_t[]> out_buf(new uint8_t[c_len + 64]);

        CPpmd7 ppmd;
        Ppmd7_Construct(&ppmd);
        bool ok = false;
        if (Ppmd7_Alloc(&ppmd, mem_bytes, &g_Alloc)) {
            Ppmd7_Init(&ppmd, static_cast<unsigned>(order));
            PpmdMemOut mout;
            mout.vt.Write = &PpmdMemOut::Write;
            mout.dst = out_buf.get();
            mout.pos = 0;
            mout.cap = c_len;
            mout.overflow = false;
            ppmd.rc.enc.Stream = &mout.vt;
            Ppmd7z_Init_RangeEnc(&ppmd);
            Ppmd7z_EncodeSymbols(&ppmd, c_src, c_src + c_len);
            Ppmd7z_Flush_RangeEnc(&ppmd);
            Ppmd7_Free(&ppmd, &g_Alloc);
            if (!mout.overflow && mout.pos < c_len) {
                comp_chunks[i].size = mout.pos;
                ok = true;
            }
        }
        if (!ok) {
            std::memcpy(out_buf.get(), c_src, c_len);
            comp_chunks[i].size = c_len;
        }
        comp_chunks[i].ptr = std::move(out_buf);
        emit_chunk_progress(c_len, prog_scale, comp_chunks[i].size);
    }

    size_t hdr_sz = 21 + static_cast<size_t>(num_chunks) * 8;
    size_t pay_sz = 0;
    for (int i = 0; i < num_chunks; ++i) pay_sz += comp_chunks[i].size;
    ByteVec container(hdr_sz + pay_sz);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "PPMD", 4); ptr += 4;
    uint64_t orig_sz = static_cast<uint64_t>(len);
    std::memcpy(ptr, &orig_sz, 8); ptr += 8;
    uint32_t n_u32 = static_cast<uint32_t>(num_chunks);
    std::memcpy(ptr, &n_u32, 4); ptr += 4;
    *ptr++ = static_cast<uint8_t>(order);
    std::memcpy(ptr, &mem_bytes, 4); ptr += 4;
    for (int i = 0; i < num_chunks; ++i) {
        uint32_t rl = static_cast<uint32_t>(chunk_sizes[i]);
        uint32_t cl = static_cast<uint32_t>(comp_chunks[i].size);
        std::memcpy(ptr, &rl, 4); ptr += 4;
        std::memcpy(ptr, &cl, 4); ptr += 4;
    }
    for (int i = 0; i < num_chunks; ++i) {
        std::memcpy(ptr, comp_chunks[i].ptr.get(), comp_chunks[i].size);
        ptr += comp_chunks[i].size;
        comp_chunks[i].ptr.reset();
    }
    return container;
}

inline ByteVec ppmd_parallel_decompress(const uint8_t* src, size_t len) {
    if (len < 21 || std::memcmp(src, "PPMD", 4) != 0) {
        throw std::runtime_error("Invalid PPMD container");
    }
    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);
    if (orig_size == 0) return ByteVec();
    uint32_t num_chunks = 0;
    std::memcpy(&num_chunks, src + 12, 4);
    uint8_t order = src[16];
    uint32_t mem_bytes = 0;
    std::memcpy(&mem_bytes, src + 17, 4);

    size_t hdr_sz = 21 + static_cast<size_t>(num_chunks) * 8;
    if (len < hdr_sz) throw std::runtime_error("Invalid PPMD header truncated");

    std::vector<uint32_t> raw_lens(num_chunks), comp_lens(num_chunks);
    std::vector<size_t> pay_offs(num_chunks), raw_offs(num_chunks);
    const uint8_t* meta = src + 21;
    size_t cp = 0, cr = 0;
    for (uint32_t i = 0; i < num_chunks; ++i) {
        std::memcpy(&raw_lens[i], meta, 4); meta += 4;
        std::memcpy(&comp_lens[i], meta, 4); meta += 4;
        pay_offs[i] = cp;
        raw_offs[i] = cr;
        cp += comp_lens[i];
        cr += raw_lens[i];
    }
    if (cr != orig_size || hdr_sz + cp > len) throw std::runtime_error("Invalid PPMD payload");
    const uint8_t* pay_ptr = src + hdr_sz;

    ByteVec out(orig_size);
    std::atomic<bool> failed{false};
    int d_threads = decode_thread_limit();
    SharedChunkPool::instance().parallel_for(static_cast<int>(num_chunks), d_threads, 1, 0ULL, [&](int i) {
        if (failed.load(std::memory_order_relaxed)) return;
        uint8_t* dst = out.data() + raw_offs[i];
        const uint8_t* c_src = pay_ptr + pay_offs[i];
        size_t c_len = comp_lens[i];
        size_t r_len = raw_lens[i];
        if (c_len == r_len) {
            std::memcpy(dst, c_src, r_len);
        } else {
            CPpmd7 ppmd;
            Ppmd7_Construct(&ppmd);
            if (!Ppmd7_Alloc(&ppmd, mem_bytes, &g_Alloc)) {
                failed = true;
                return;
            }
            Ppmd7_Init(&ppmd, static_cast<unsigned>(order));
            PpmdMemIn min_s;
            min_s.vt.Read = &PpmdMemIn::Read;
            min_s.src = c_src;
            min_s.pos = 0;
            min_s.len = c_len;
            ppmd.rc.dec.Stream = &min_s.vt;
            if (!Ppmd7z_RangeDec_Init(&ppmd.rc.dec)) {
                Ppmd7_Free(&ppmd, &g_Alloc);
                failed = true;
                return;
            }
            for (size_t j = 0; j < r_len; ++j) {
                int sym = Ppmd7z_DecodeSymbol(&ppmd);
                if (sym < 0) {
                    failed = true;
                    break;
                }
                dst[j] = static_cast<uint8_t>(sym);
            }
            Ppmd7_Free(&ppmd, &g_Alloc);
        }
    });
    if (failed) throw std::runtime_error("PPMD parallel decompression failed");
    return out;
}

inline ByteVec lrm_ppmd_compress(const uint8_t* src, size_t len, double prog_scale = 1.0) {
    if (!g_fast_mode && len >= 4ULL * 1024 * 1024) {
        int mode = g_comp_level >= 9 ? 3 : (g_comp_level >= 7 ? 1 : 0);
        auto lrm_res = precond::lrm_encode(src, len, mode);
        if (lrm_res.applied) {
            std::future<ByteVec> tok_fut;
            if (lrm_res.tokens.size() >= 65536 && global_thread_limit() >= 3) {
                tok_fut = std::async(std::launch::async, [&]() {
                    return bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0, 0.0);
                });
            }
            double lit_scale = lrm_res.literals.empty()
                ? prog_scale
                : (prog_scale * static_cast<double>(len) / static_cast<double>(lrm_res.literals.size()));
            ByteVec lit_comp = ppmd_parallel_compress(lrm_res.literals.data(), lrm_res.literals.size(), 8, 16, 0, lit_scale);
            ByteVec tok_comp = tok_fut.valid()
                ? tok_fut.get()
                : bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0, 0.0);

            ByteVec container(24 + tok_comp.size() + lit_comp.size());
            uint8_t* wp = container.data();
            std::memcpy(wp, "PLRM", 4); wp += 4;
            uint64_t orig_sz = static_cast<uint64_t>(len);
            std::memcpy(wp, &orig_sz, 8); wp += 8;
            uint32_t tok_sz = static_cast<uint32_t>(tok_comp.size());
            std::memcpy(wp, &tok_sz, 4); wp += 4;
            if (!tok_comp.empty()) { std::memcpy(wp, tok_comp.data(), tok_comp.size()); wp += tok_comp.size(); }
            uint64_t lit_sz = static_cast<uint64_t>(lrm_res.literals.size());
            std::memcpy(wp, &lit_sz, 8); wp += 8;
            if (!lit_comp.empty()) { std::memcpy(wp, lit_comp.data(), lit_comp.size()); }
            return container;
        }
    }
    return ppmd_parallel_compress(src, len, 8, 16, 0, prog_scale);
}

inline ByteVec lrm_bsc_compress(const uint8_t* src, size_t len, int coder = 3, int lzp_hash = 15, int lzp_min = 72, int num_chunks_arg = 0, double prog_scale = 1.0, ByteVec* release_src = nullptr) {
    const int max_t = worker_thread_limit();
    const bool skip_small_solid = (g_comp_level >= 5 && g_comp_level < 9 && max_t == 1 && len <= 64ULL * 1024 * 1024);
    if (!g_fast_mode && !skip_small_solid && len >= 4ULL * 1024 * 1024) {
        int mode = g_fast_mode ? 2 : (g_comp_level >= 9 ? 3 : ((g_comp_level >= 5) ? 1 : 0));
        size_t far_d = (g_comp_level >= 9) ? (32ULL * 1024 * 1024) : ((g_comp_level >= 5) ? (48ULL * 1024 * 1024) : (4ULL * 1024 * 1024));
        size_t min_loc = (g_comp_level >= 9) ? 192 : ((g_comp_level >= 5) ? 256 : 64);
        auto lrm_res = precond::lrm_encode(src, len, mode, far_d, min_loc);
        if (lrm_res.applied) {
            if (release_src) ByteVec().swap(*release_src);
            std::future<ByteVec> tok_fut;
            if (lrm_res.tokens.size() >= 65536 && global_thread_limit() >= 3) {
                tok_fut = std::async(std::launch::async, [&]() {
                    return bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0, 0.0);
                });
            }
            uint64_t lit_sz = static_cast<uint64_t>(lrm_res.literals.size());
            double lit_scale = lrm_res.literals.empty()
                ? prog_scale
                : (prog_scale * static_cast<double>(len) / static_cast<double>(lrm_res.literals.size()));
            ByteVec lit_comp = bsc_parallel_compress(
                lrm_res.literals.data(), lrm_res.literals.size(),
                coder, lzp_hash, lzp_min, num_chunks_arg, lit_scale);
            ByteVec().swap(lrm_res.literals);
            ByteVec tok_comp = tok_fut.valid()
                ? tok_fut.get()
                : bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0, 0.0);
            ByteVec().swap(lrm_res.tokens);

            ByteVec container(24 + tok_comp.size() + lit_comp.size());
            uint8_t* wp = container.data();
            std::memcpy(wp, "PLRM", 4); wp += 4;
            uint64_t orig_sz = static_cast<uint64_t>(len);
            std::memcpy(wp, &orig_sz, 8); wp += 8;
            uint32_t tok_sz = static_cast<uint32_t>(tok_comp.size());
            std::memcpy(wp, &tok_sz, 4); wp += 4;
            if (!tok_comp.empty()) { std::memcpy(wp, tok_comp.data(), tok_comp.size()); wp += tok_comp.size(); }
            std::memcpy(wp, &lit_sz, 8); wp += 8;
            if (!lit_comp.empty()) { std::memcpy(wp, lit_comp.data(), lit_comp.size()); }
            ByteVec().swap(tok_comp);
            ByteVec().swap(lit_comp);
            return container;
        }
    }
    return bsc_parallel_compress(src, len, coder, lzp_hash, lzp_min, num_chunks_arg, prog_scale);
}

inline ByteVec lrm_lzma2_compress(const uint8_t* src, size_t len, int dict_mb = 16, int fb = 64, int mc = 24, int lc = 3, int lp = 0, int pb = 2, int level = 6, double prog_scale = 1.0, ByteVec* release_src = nullptr, bool scan_exec = true, bool fast_pixel_l9 = false) {
    if (scan_exec && !fast_pixel_l9 && !g_fast_mode && len >= 4ULL * 1024 * 1024 && len <= 512ULL * 1024 * 1024) {
        struct MachoSecRange {
            uint64_t off;
            uint64_t sz;
            uint8_t arch; // 1=ARM64, 2=X86_64
        };
        std::vector<MachoSecRange> sec_ranges;
        // Scan for 64-bit LE Mach-O (0xFEEDFACF -> CF FA ED FE) and 64-bit LE ELF (0x7F 'E' 'L' 'F')
        const uint8_t* m_hit = nullptr;
        const uint8_t* e_hit = nullptr;
        bool m_done = false, e_done = false;
        for (size_t p = 0; p + 64 <= len; ) {
            if (!m_done && (!m_hit || m_hit < src + p)) {
                m_hit = static_cast<const uint8_t*>(std::memchr(src + p, 0xCF, (len - 32) - p + 1));
                if (!m_hit) m_done = true;
            }
            if (!e_done && (!e_hit || e_hit < src + p)) {
                e_hit = static_cast<const uint8_t*>(std::memchr(src + p, 0x7F, (len - 64) - p + 1));
                if (!e_hit) e_done = true;
            }
            const uint8_t* hit = nullptr;
            if (m_hit && e_hit) hit = std::min(m_hit, e_hit);
            else hit = m_hit ? m_hit : e_hit;
            if (!hit) break;
            size_t pos = static_cast<size_t>(hit - src);
            if (src[pos] == 0x7F && pos + 64 <= len &&
                src[pos + 1] == 'E' && src[pos + 2] == 'L' && src[pos + 3] == 'F' &&
                src[pos + 4] == 2 && src[pos + 5] == 1) { // ELF64 LE
                uint16_t e_machine = 0, e_phentsize = 0, e_phnum = 0;
                uint64_t e_phoff = 0;
                std::memcpy(&e_machine, src + pos + 18, 2);
                std::memcpy(&e_phoff, src + pos + 32, 8);
                std::memcpy(&e_phentsize, src + pos + 54, 2);
                std::memcpy(&e_phnum, src + pos + 56, 2);
                uint8_t arch = (e_machine == 183) ? 1 : ((e_machine == 62) ? 2 : 0);
                if (arch != 0 && e_phnum > 0 && e_phnum <= 128 && e_phentsize >= 56 &&
                    e_phoff >= 64 && pos + e_phoff + static_cast<size_t>(e_phnum) * e_phentsize <= len) {
                    size_t max_seg_end = pos + 64;
                    for (uint16_t pi = 0; pi < e_phnum; ++pi) {
                        size_t ph = pos + static_cast<size_t>(e_phoff) + static_cast<size_t>(pi) * e_phentsize;
                        uint32_t p_type = 0, p_flags = 0;
                        uint64_t p_offset = 0, p_filesz = 0;
                        std::memcpy(&p_type, src + ph, 4);
                        std::memcpy(&p_flags, src + ph + 4, 4);
                        std::memcpy(&p_offset, src + ph + 8, 8);
                        std::memcpy(&p_filesz, src + ph + 32, 8);
                        if (p_type == 1 && (p_flags & 1) != 0 && p_filesz >= 64 &&
                            p_offset >= 64 && pos + p_offset + p_filesz <= len) {
                            uint64_t abs_off = static_cast<uint64_t>(pos + p_offset);
                            uint64_t fsz = (arch == 1) ? (p_filesz & ~3ULL) : p_filesz;
                            if (sec_ranges.empty() || abs_off >= sec_ranges.back().off + sec_ranges.back().sz) {
                                sec_ranges.push_back(MachoSecRange{abs_off, fsz, arch});
                                if (abs_off + p_filesz > max_seg_end) {
                                    max_seg_end = static_cast<size_t>(abs_off + p_filesz);
                                }
                            }
                        }
                    }
                    if (max_seg_end > pos + 64) {
                        p = max_seg_end;
                        continue;
                    }
                }
            }
            if (src[pos] == 0xCF && pos + 32 <= len &&
                src[pos + 1] == 0xFA && src[pos + 2] == 0xED && src[pos + 3] == 0xFE) {
                uint32_t cputype = 0, ncmds = 0, sizeofcmds = 0;
                std::memcpy(&cputype, src + pos + 4, 4);
                std::memcpy(&ncmds, src + pos + 16, 4);
                std::memcpy(&sizeofcmds, src + pos + 20, 4);
                uint8_t arch = (cputype == 0x0100000Cu) ? 1 : ((cputype == 0x01000007u) ? 2 : 0);
                if (arch != 0 && ncmds > 0 && ncmds <= 4096 &&
                    sizeofcmds >= 8 && pos + 32 + sizeofcmds <= len) {
                    size_t cmd_off = pos + 32;
                    size_t cmd_end = cmd_off + sizeofcmds;
                    size_t max_sec_end = pos + 32 + sizeofcmds;
                    for (uint32_t ci = 0; ci < ncmds && cmd_off + 8 <= cmd_end; ++ci) {
                        uint32_t cmd = 0, cmdsize = 0;
                        std::memcpy(&cmd, src + cmd_off, 4);
                        std::memcpy(&cmdsize, src + cmd_off + 4, 4);
                        if (cmdsize < 8 || cmd_off + cmdsize > cmd_end) break;
                        if (cmd == 0x19u && cmdsize >= 72) { // LC_SEGMENT_64
                            uint32_t nsects = 0;
                            std::memcpy(&nsects, src + cmd_off + 64, 4);
                            if (72ULL + static_cast<uint64_t>(nsects) * 80ULL <= cmdsize) {
                                for (uint32_t si = 0; si < nsects; ++si) {
                                    size_t sh = cmd_off + 72 + static_cast<size_t>(si) * 80;
                                    if (std::memcmp(src + sh, "__text\0", 7) == 0 &&
                                        std::memcmp(src + sh + 16, "__TEXT\0", 7) == 0) {
                                        uint64_t sec_sz = 0;
                                        uint32_t sec_off = 0;
                                        std::memcpy(&sec_sz, src + sh + 40, 8);
                                        std::memcpy(&sec_off, src + sh + 48, 4);
                                        if (sec_sz >= 64 && sec_off >= 32 + sizeofcmds &&
                                            pos + sec_off + sec_sz <= len) {
                                            uint64_t abs_off = static_cast<uint64_t>(pos + sec_off);
                                            uint64_t fsz = (arch == 1) ? (sec_sz & ~3ULL) : sec_sz;
                                            if (sec_ranges.empty() || abs_off >= sec_ranges.back().off + sec_ranges.back().sz) {
                                                sec_ranges.push_back(MachoSecRange{abs_off, fsz, arch});
                                                if (abs_off + sec_sz > max_sec_end) {
                                                    max_sec_end = static_cast<size_t>(abs_off + sec_sz);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        cmd_off += cmdsize;
                    }
                    if (max_sec_end > pos + 32) {
                        p = max_sec_end;
                        continue;
                    }
                }
            }
            p = pos + 1;
        }
        if (!sec_ranges.empty()) {
            ByteVec filtered(src, src + len);
            if (release_src) ByteVec().swap(*release_src);
            #pragma omp parallel for schedule(dynamic, 1) if(sec_ranges.size() >= 4)
            for (int ri = 0; ri < static_cast<int>(sec_ranges.size()); ++ri) {
                const auto& r = sec_ranges[ri];
                if (r.arch == 1 && r.sz >= 4) {
                    z7_BranchConv_ARM64_Enc(filtered.data() + r.off, static_cast<SizeT>(r.sz), 0);
                } else if (r.arch == 2 && r.sz >= 16) {
                    UInt32 st = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
                    z7_BranchConvSt_X86_Enc(filtered.data() + r.off, static_cast<SizeT>(r.sz), 0, &st);
                }
            }
            ByteVec inner;
            size_t far_d = (g_comp_level >= 9)
                ? ((len > 128ULL * 1024 * 1024) ? (64ULL * 1024 * 1024) : (32ULL * 1024 * 1024))
                : ((len > 128ULL * 1024 * 1024) ? (48ULL * 1024 * 1024) : ((g_comp_level >= 5) ? (32ULL * 1024 * 1024) : (4ULL * 1024 * 1024)));
            size_t min_loc = (g_comp_level >= 9)
                ? ((len > 128ULL * 1024 * 1024) ? 2048 : 192)
                : ((len > 128ULL * 1024 * 1024) ? 256 : ((g_comp_level >= 5) ? 128 : 64));
            auto lrm_res = precond::lrm_encode(filtered.data(), filtered.size(), (g_comp_level >= 9) ? 3 : ((g_comp_level >= 5) ? 1 : 0), far_d, min_loc);
            if (lrm_res.applied) {
                ByteVec().swap(filtered);
                ByteVec tok_comp;
                {
                    SuppressProgress sp;
                    tok_comp = bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0);
                }
                ByteVec().swap(lrm_res.tokens);
                int max_t = worker_thread_limit();
                int lit_chunks = (g_comp_level >= 9)
                    ? 0
                    : ((g_comp_level >= 7)
                        ? std::min(6, std::max(2, (int)((lrm_res.literals.size() + 25165823) / 25165824)))
                        : ((g_comp_level >= 5)
                            ? ((max_t == 1 && lrm_res.literals.size() <= 64ULL * 1024 * 1024) ? 1 : 0)
                            : std::min(max_t, std::max(6, (int)((lrm_res.literals.size() + 4194303) / 4194304)))));
                int lit_dict = (g_comp_level <= 4) ? std::min(dict_mb, 8) : ((g_comp_level == 5) ? std::max(dict_mb, 48) : dict_mb);
                int lit_fb   = (g_comp_level <= 4) ? std::min(fb, 32) : ((g_comp_level == 5) ? std::max(fb, 64) : fb);
                int lit_mc   = (g_comp_level <= 4) ? std::min(mc, 16) : ((g_comp_level == 5) ? std::max(mc, 24) : mc);
                int lit_lvl  = (g_comp_level <= 4) ? std::min(level, 5) : level;
                uint64_t lit_sz = static_cast<uint64_t>(lrm_res.literals.size());
                double lit_scale = lrm_res.literals.empty()
                    ? prog_scale
                    : (prog_scale * static_cast<double>(len) / static_cast<double>(lrm_res.literals.size()));
                ByteVec lit_comp = lzma2_parallel_compress(
                    lrm_res.literals.data(), lrm_res.literals.size(),
                    lit_dict, lit_fb, lit_mc, lit_chunks, lc, lp, pb, lit_lvl, lit_scale);
                ByteVec().swap(lrm_res.literals);

                inner.resize(24 + tok_comp.size() + lit_comp.size());
                uint8_t* iwp = inner.data();
                std::memcpy(iwp, "PLRM", 4); iwp += 4;
                uint64_t orig_sz = static_cast<uint64_t>(len);
                std::memcpy(iwp, &orig_sz, 8); iwp += 8;
                uint32_t tok_sz = static_cast<uint32_t>(tok_comp.size());
                std::memcpy(iwp, &tok_sz, 4); iwp += 4;
                if (!tok_comp.empty()) { std::memcpy(iwp, tok_comp.data(), tok_comp.size()); iwp += tok_comp.size(); }
                std::memcpy(iwp, &lit_sz, 8); iwp += 8;
                if (!lit_comp.empty()) { std::memcpy(iwp, lit_comp.data(), lit_comp.size()); }
                ByteVec().swap(tok_comp);
                ByteVec().swap(lit_comp);
            } else {
                inner = lzma2_parallel_compress(filtered.data(), filtered.size(), dict_mb, fb, mc, 0, lc, lp, pb, level, prog_scale);
            }
            uint32_t n_sec = static_cast<uint32_t>(sec_ranges.size());
            ByteVec pmch(8 + static_cast<size_t>(n_sec) * 17 + inner.size());
            uint8_t* pwp = pmch.data();
            std::memcpy(pwp, "PMCH", 4); pwp += 4;
            std::memcpy(pwp, &n_sec, 4); pwp += 4;
            for (const auto& r : sec_ranges) {
                std::memcpy(pwp, &r.off, 8); pwp += 8;
                std::memcpy(pwp, &r.sz, 8); pwp += 8;
                *pwp++ = r.arch;
            }
            if (!inner.empty()) { std::memcpy(pwp, inner.data(), inner.size()); }
            return pmch;
        }
    }
    if (!g_fast_mode && len >= 4ULL * 1024 * 1024 && (len <= 512ULL * 1024 * 1024 || g_comp_level >= 9)) {
        const bool is_sparse_4 = (len > 512ULL * 1024 * 1024 && g_comp_level >= 9);
        uint64_t lrm_avail_r = 0, lrm_total_r = 0;
        available_ram_bytes(lrm_avail_r, lrm_total_r);
        if (is_sparse_4 && lrm_avail_r < static_cast<uint64_t>(len) + (2ULL << 30)) {
            return lzma2_parallel_compress(src, len, dict_mb, fb, mc, 0, lc, lp, pb, level, prog_scale, fast_pixel_l9);
        }
        const int lrm_max_t = worker_thread_limit();
        const bool l5_multichunk = (g_comp_level >= 5 && g_comp_level < 7 && lrm_max_t > 1);
        size_t far_d = is_sparse_4
            ? (64ULL * 1024 * 1024)
            : ((g_comp_level >= 9)
                ? ((len > 128ULL * 1024 * 1024) ? (64ULL * 1024 * 1024) : (32ULL * 1024 * 1024))
                : (l5_multichunk
                    ? (8ULL * 1024 * 1024)
                    : ((len > 128ULL * 1024 * 1024) ? (48ULL * 1024 * 1024) : ((g_comp_level >= 5) ? (32ULL * 1024 * 1024) : (4ULL * 1024 * 1024)))));
        size_t min_loc = is_sparse_4
            ? 256
            : ((g_comp_level >= 9)
                ? ((len > 128ULL * 1024 * 1024) ? 2048 : 192)
                : ((len > 128ULL * 1024 * 1024) ? 256 : ((g_comp_level >= 5) ? 128 : 64)));
        int lrm_mode = is_sparse_4 ? 4 : ((g_comp_level >= 9) ? 3 : ((g_comp_level >= 5) ? 1 : 0));
        auto lrm_res = precond::lrm_encode(src, len, lrm_mode, far_d, min_loc);
        if (lrm_res.applied) {
            if (release_src) ByteVec().swap(*release_src);
            int max_t = worker_thread_limit();
            int lit_chunks = (is_sparse_4 || g_comp_level >= 9)
                ? 0
                : ((g_comp_level >= 7)
                    ? std::min(6, std::max(2, (int)((lrm_res.literals.size() + 25165823) / 25165824)))
                    : ((g_comp_level >= 5)
                        ? ((max_t == 1 && lrm_res.literals.size() <= 64ULL * 1024 * 1024) ? 1 : 0)
                        : std::min(max_t, std::max(6, (int)((lrm_res.literals.size() + 4194303) / 4194304)))));
            int lit_dict = (g_comp_level <= 4) ? std::min(dict_mb, 8) : ((g_comp_level == 5) ? std::max(dict_mb, 48) : dict_mb);
            int lit_fb   = (g_comp_level <= 4) ? std::min(fb, 32) : ((g_comp_level == 5) ? std::max(fb, 64) : fb);
            int lit_mc   = (g_comp_level <= 4) ? std::min(mc, 16) : ((g_comp_level == 5) ? std::max(mc, 24) : mc);
            int lit_lvl  = (g_comp_level <= 4) ? std::min(level, 5) : level;
            uint64_t lit_sz = static_cast<uint64_t>(lrm_res.literals.size());
            double lit_scale = lrm_res.literals.empty()
                ? prog_scale
                : (prog_scale * static_cast<double>(len) / static_cast<double>(lrm_res.literals.size()));
            ByteVec tok_comp, lit_comp;
            if (lrm_res.tokens.size() >= 262144 && max_t >= 2) {
                std::exception_ptr tok_err;
                ThreadBorrow tok_tb(2);
                std::thread tok_thr([&]() {
                    try {
                        SuppressProgress sp;
                        tok_comp = bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0);
                        ByteVec().swap(lrm_res.tokens);
                    } catch (...) {
                        tok_err = std::current_exception();
                    }
                });
                lit_comp = lzma2_parallel_compress(
                    lrm_res.literals.data(), lrm_res.literals.size(),
                    lit_dict, lit_fb, lit_mc, lit_chunks, lc, lp, pb, lit_lvl, lit_scale, fast_pixel_l9);
                ByteVec().swap(lrm_res.literals);
                tok_thr.join();
                if (tok_err) std::rethrow_exception(tok_err);
            } else {
                {
                    SuppressProgress sp;
                    tok_comp = bsc_parallel_compress(lrm_res.tokens.data(), lrm_res.tokens.size(), 3, 15, 72, 0);
                }
                ByteVec().swap(lrm_res.tokens);
                lit_comp = lzma2_parallel_compress(
                    lrm_res.literals.data(), lrm_res.literals.size(),
                    lit_dict, lit_fb, lit_mc, lit_chunks, lc, lp, pb, lit_lvl, lit_scale, fast_pixel_l9);
                ByteVec().swap(lrm_res.literals);
            }

            ByteVec container(24 + tok_comp.size() + lit_comp.size());
            uint8_t* wp = container.data();
            std::memcpy(wp, "PLRM", 4); wp += 4;
            uint64_t orig_sz = static_cast<uint64_t>(len);
            std::memcpy(wp, &orig_sz, 8); wp += 8;
            uint32_t tok_sz = static_cast<uint32_t>(tok_comp.size());
            std::memcpy(wp, &tok_sz, 4); wp += 4;
            if (!tok_comp.empty()) { std::memcpy(wp, tok_comp.data(), tok_comp.size()); wp += tok_comp.size(); }
            std::memcpy(wp, &lit_sz, 8); wp += 8;
            if (!lit_comp.empty()) { std::memcpy(wp, lit_comp.data(), lit_comp.size()); }
            ByteVec().swap(tok_comp);
            ByteVec().swap(lit_comp);
            return container;
        }
    }
    return lzma2_parallel_compress(src, len, dict_mb, fb, mc, 0, lc, lp, pb, level, prog_scale, fast_pixel_l9);
}

inline ByteVec macho_lrm_lzma2_decompress(const uint8_t* src, size_t len) {
    if (len < 8 || std::memcmp(src, "PMCH", 4) != 0) {
        throw std::runtime_error("Invalid PMCH container");
    }
    uint32_t n_sec = 0;
    std::memcpy(&n_sec, src + 4, 4);
    size_t hdr_sz = 8ULL + static_cast<size_t>(n_sec) * 17ULL;
    if (hdr_sz > len) {
        throw std::runtime_error("Invalid PMCH header truncated");
    }
    ByteVec out = lzma_auto_decompress(src + hdr_sz, len - hdr_sz);
    std::atomic<bool> sec_oob{false};
    #pragma omp parallel for schedule(dynamic, 1) if(n_sec >= 4)
    for (int i = 0; i < static_cast<int>(n_sec); ++i) {
        size_t rec = 8 + static_cast<size_t>(i) * 17;
        uint64_t off = 0, sz = 0;
        std::memcpy(&off, src + rec, 8);
        std::memcpy(&sz, src + rec + 8, 8);
        uint8_t arch = src[rec + 16];
        if (off + sz > out.size()) {
            sec_oob.store(true, std::memory_order_relaxed);
            continue;
        }
        if (arch == 1 && sz >= 4) {
            z7_BranchConv_ARM64_Dec(out.data() + off, static_cast<SizeT>(sz), 0);
        } else if (arch == 2 && sz >= 16) {
            UInt32 st = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Dec(out.data() + off, static_cast<SizeT>(sz), 0, &st);
        }
    }
    if (sec_oob.load(std::memory_order_relaxed)) {
        throw std::runtime_error("Invalid PMCH section range");
    }
    return out;
}

inline ByteVec lrm_lzma2_decompress(const uint8_t* src, size_t len) {
    if (len < 24 || std::memcmp(src, "PLRM", 4) != 0) {
        throw std::runtime_error("Invalid PLRM container");
    }
    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);
    uint32_t tok_sz = 0;
    std::memcpy(&tok_sz, src + 12, 4);
    if (16ULL + tok_sz + 8ULL > len) {
        throw std::runtime_error("Invalid PLRM container truncated");
    }
    uint64_t lit_orig = 0;
    std::memcpy(&lit_orig, src + 16 + tok_sz, 8);
    ByteVec tokens, literals;
    if (omp_get_max_threads() > 1 && tok_sz >= 512ULL * 1024) {
        std::exception_ptr tok_err;
        std::thread tok_thr([&]() {
            g_tl_decode_threads = (tok_sz >= (1ULL << 20)) ? std::max(1, global_thread_limit() / 4) : 1;
            try { tokens = bsc_parallel_decompress(src + 16, tok_sz); }
            catch (...) { tok_err = std::current_exception(); }
            g_tl_decode_threads = 0;
        });
        literals = lzma_auto_decompress(src + 24 + tok_sz, len - 24 - tok_sz);
        tok_thr.join();
        if (tok_err) std::rethrow_exception(tok_err);
    } else {
        tokens = bsc_parallel_decompress(src + 16, tok_sz);
        literals = lzma_auto_decompress(src + 24 + tok_sz, len - 24 - tok_sz);
    }
    if (literals.size() != lit_orig) {
        throw std::runtime_error("PLRM literal size mismatch");
    }
    ByteVec out;
    if (!precond::lrm_decode(literals.data(), literals.size(), tokens.data(), tokens.size(), orig_size, out)) {
        throw std::runtime_error("PLRM lrm_decode failed");
    }
    return out;
}

// Router: decide whether LZMA2 beats BWT for a binary stream (multi-slice probe).
inline bool should_use_lzma2_for_text(const uint8_t* data, size_t len) {
    if (g_fast_mode || !data || len < 2ULL * 1024 * 1024) return false;
    const size_t slice = 64 * 1024;
    const size_t pos3[3] = { len * 15 / 100, len * 50 / 100, len * 85 / 100 };
    const size_t sample_len = slice * 3;
    std::unique_ptr<uint8_t[]> sample(new uint8_t[sample_len]);
    for (int s = 0; s < 3; ++s) {
        size_t off = std::min(pos3[s], len - slice);
        std::memcpy(sample.get() + static_cast<size_t>(s) * slice, data + off, slice);
    }

    bsc_init_once();
    std::unique_ptr<uint8_t[]> out(new uint8_t[sample_len + LIBBSC_HEADER_SIZE + 128]);
    size_t bsc_sz = sample_len;
    int br = bsc_compress(sample.get(), out.get(), static_cast<int>(sample_len),
                          15, 72, LIBBSC_BLOCKSORTER_ST4, LIBBSC_CODER_QLFC_FAST, LIBBSC_FEATURE_FASTMODE);
    if (br > 0) bsc_sz = static_cast<size_t>(br);

    size_t lz_sz = sample_len;
    CLzmaEncProps lp;
    LzmaEncProps_Init(&lp);
    lp.level = 3;
    lp.dictSize = 512 * 1024;
    lp.fb = 32;
    lp.mc = 16;
    lp.btMode = 1;
    lp.numHashBytes = 4;
    lp.numThreads = 1;
    lp.writeEndMark = 0;
    SizeT dl = sample_len + 128;
    Byte pe[5];
    SizeT ps = 5;
    if (LzmaEncode(out.get(), &dl, sample.get(), static_cast<SizeT>(sample_len), &lp, pe, &ps, 0, NULL, &g_Alloc, &g_Alloc) == SZ_OK) {
        lz_sz = static_cast<size_t>(dl);
    }
    const uint64_t thresh = (g_comp_level >= 9) ? 102ULL : 100ULL;
    return lz_sz * 100ULL <= bsc_sz * thresh;
}

inline bool should_use_lzma2_for_binary(const uint8_t* data, size_t len) {
    if (g_fast_mode || !data || len < 256ULL * 1024) return false;
    if (len < 2ULL * 1024 * 1024) {
        const size_t sample_len = std::min<size_t>(len, 65536);
        const size_t off = (len - sample_len) / 2;
        const uint8_t* s_ptr = data + off;
        size_t printable = 0;
        const size_t chk = std::min<size_t>(sample_len, 4096);
        for (size_t i = 0; i < chk; ++i) {
            uint8_t c = s_ptr[i];
            if ((c >= 32 && c <= 126) || c == 9 || c == 10 || c == 13) ++printable;
        }
        if ((double)printable / (double)chk >= 0.78) return false;

        bsc_init_once();
        std::unique_ptr<uint8_t[]> out(new uint8_t[sample_len + LIBBSC_HEADER_SIZE + 128]);
        size_t bsc_sz = sample_len;
        int br = bsc_compress(s_ptr, out.get(), (int)sample_len, 15, 72, LIBBSC_BLOCKSORTER_BWT, 3, LIBBSC_FEATURE_FASTMODE);
        if (br > 0) bsc_sz = (size_t)br;

        size_t lz_sz = sample_len;
        CLzmaEncProps lp;
        LzmaEncProps_Init(&lp);
        lp.level = 3;
        lp.dictSize = 128 * 1024;
        lp.fb = 32;
        lp.mc = 16;
        lp.btMode = 1;
        lp.numHashBytes = 4;
        lp.numThreads = 1;
        lp.writeEndMark = 0;
        SizeT dl = sample_len + 128;
        Byte pe[5];
        SizeT ps = 5;
        if (LzmaEncode(out.get(), &dl, s_ptr, (SizeT)sample_len, &lp, pe, &ps, 0, NULL, &g_Alloc, &g_Alloc) == SZ_OK) {
            lz_sz = (size_t)dl;
        }
        const size_t incomp = sample_len * 985 / 1000;
        if (bsc_sz >= incomp && lz_sz >= incomp) return true;
        return lz_sz * 100ULL <= bsc_sz * 98ULL;
    }
    const bool large_stream = (len > 128ULL * 1024 * 1024);
    const size_t slice = large_stream ? (96 * 1024) : (128 * 1024);
    const int n_slices = large_stream ? 5 : 3;
    const size_t pos5[5] = { len * 10 / 100, len * 30 / 100, len * 50 / 100, len * 70 / 100, len * 90 / 100 };
    const size_t pos3[3] = { len * 15 / 100, len * 50 / 100, len * 85 / 100 };
    const size_t* positions = large_stream ? pos5 : pos3;

    size_t printable = 0, checked = 0;
    for (int s = 0; s < n_slices; ++s) {
        size_t off = std::min(positions[s], len - slice);
        const uint8_t* p = data + off;
        for (size_t i = 0; i < 4096; ++i) {
            uint8_t c = p[i];
            if ((c >= 32 && c <= 126) || c == 9 || c == 10 || c == 13) ++printable;
        }
        checked += 4096;
    }
    if ((double)printable / (double)checked >= 0.78) return false;

    const size_t sample_len = slice * static_cast<size_t>(n_slices);
    std::unique_ptr<uint8_t[]> sample(new uint8_t[sample_len]);
    for (int s = 0; s < n_slices; ++s) {
        size_t off = std::min(positions[s], len - slice);
        std::memcpy(sample.get() + static_cast<size_t>(s) * slice, data + off, slice);
    }

    bsc_init_once();
    size_t bsc_sz = sample_len;
    {
        std::unique_ptr<uint8_t[]> out(new uint8_t[sample_len + LIBBSC_HEADER_SIZE + 64]);
        int r = bsc_compress(sample.get(), out.get(), (int)sample_len, 15, 72, LIBBSC_BLOCKSORTER_ST4, LIBBSC_CODER_QLFC_FAST, LIBBSC_FEATURE_FASTMODE);
        if (r > 0) bsc_sz = (size_t)r;
    }
    size_t lz_sz = sample_len;
    {
        CLzmaEncProps lp;
        LzmaEncProps_Init(&lp);
        lp.level = 1;
        lp.dictSize = 128 * 1024;
        lp.fb = 32;
        lp.mc = 8;
        lp.btMode = 0;
        lp.numHashBytes = 4;
        lp.numThreads = 1;
        lp.writeEndMark = 0;
        SizeT dl = sample_len + 128;
        std::unique_ptr<uint8_t[]> out(new uint8_t[dl]);
        Byte pe[5];
        SizeT ps = 5;
        SRes r = LzmaEncode(out.get(), &dl, sample.get(), (SizeT)sample_len, &lp, pe, &ps, 0, NULL, &g_Alloc, &g_Alloc);
        if (r == SZ_OK) lz_sz = (size_t)dl;
    }
    const size_t incompressible = sample_len * 985 / 1000;
    if (bsc_sz >= incompressible && lz_sz >= incompressible) return true;
    if (large_stream) return lz_sz * 100ULL <= bsc_sz * 125ULL;
    if (len >= 16ULL * 1024 * 1024) return lz_sz * 100ULL <= bsc_sz * (g_ultra_mode ? 101ULL : 102ULL);
    return lz_sz * 100ULL <= bsc_sz * 98ULL;
}

// X86 Executable Compression / Decompression via BCJ2 + LZMA/BSC
inline ByteVec exec_x86_compress(const uint8_t* src, size_t len, int dict_mb = 4, int fb = 64, int mc = 16, double prog_scale = 1.0, ByteVec* release_src = nullptr) {
    if (len < 64) {
        return lzma_parallel_compress(src, len, dict_mb, fb, mc, 0, 3, 0, 2, 5, prog_scale);
    }
    if (g_fast_mode) {
        ByteVec res = lzma2_parallel_compress(
            src, len,
            (g_comp_level <= 1) ? 2 : 4,
            16,
            (g_comp_level <= 1) ? 4 : 8,
            0, 3, 0, 2,
            (g_comp_level <= 1) ? 1 : 3,
            prog_scale);
        if (release_src) ByteVec().swap(*release_src);
        return res;
    }

    CBcj2Enc enc;
    Bcj2Enc_Init(&enc);
    Bcj2Enc_SET_FileSize(&enc, len);
    enc.relatLimit = BCJ2_ENC_RELAT_LIMIT_DEFAULT;
    enc.fileIp64 = 0;
    enc.ip64 = 0;
    enc.src = src;
    enc.srcLim = src + len;

    ByteVec buf_main(len + 64);
    ByteVec buf_call(len / 4 + 4096);
    ByteVec buf_jump(len / 4 + 4096);
    ByteVec buf_rc(len / 8 + 4096);

    ByteVec* bufs[4] = { &buf_main, &buf_call, &buf_jump, &buf_rc };
    for (int s = 0; s < 4; ++s) {
        enc.bufs[s] = bufs[s]->data();
        enc.lims[s] = bufs[s]->data() + bufs[s]->size();
    }

    enc.finishMode = BCJ2_ENC_FINISH_MODE_END_STREAM;
    for (;;) {
        Bcj2Enc_Encode(&enc);
        if (enc.state < 4) {
            int s = static_cast<int>(enc.state);
            size_t used = static_cast<size_t>(enc.bufs[s] - bufs[s]->data());
            size_t new_cap = std::max(bufs[s]->size() * 2ULL, used + 65536ULL);
            bufs[s]->resize(new_cap);
            enc.bufs[s] = bufs[s]->data() + used;
            enc.lims[s] = bufs[s]->data() + new_cap;
            continue;
        }
        break;
    }
    if (enc.state != BCJ2_ENC_STATE_FINISHED) {
        return lzma_parallel_compress(src, len, dict_mb, fb, mc, 0, 3, 0, 2, 5, prog_scale);
    }
    if (release_src) ByteVec().swap(*release_src);

    size_t out_main_len = (size_t)(enc.bufs[BCJ2_STREAM_MAIN] - buf_main.data());
    size_t out_call_len = (size_t)(enc.bufs[BCJ2_STREAM_CALL] - buf_call.data());
    size_t out_jump_len = (size_t)(enc.bufs[BCJ2_STREAM_JUMP] - buf_jump.data());
    size_t out_rc_len   = (size_t)(enc.bufs[BCJ2_STREAM_RC]   - buf_rc.data());

    double main_scale = (out_main_len > 0)
        ? (prog_scale * static_cast<double>(len) / static_cast<double>(out_main_len))
        : prog_scale;
    ByteVec c_main, c_call, c_jump, c_rc;
    ThreadBorrow aux_tb(len >= 512ULL * 1024 ? 2 : 1);
    if (aux_tb.total() >= 2 && len >= 512ULL * 1024) {
        const bool par_aux = (global_thread_limit() >= 4);
        std::future<ByteVec> f_call, f_jump, f_rc;
        std::exception_ptr aux_err;
        std::thread aux_thr;
        if (par_aux && (out_call_len >= 262144 || out_jump_len >= 262144 || out_rc_len >= 262144)) {
            if (out_call_len >= 262144) {
                f_call = std::async(std::launch::async, [&]() {
                    ByteVec r = bsc_parallel_compress(buf_call.data(), out_call_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_call);
                    return r;
                });
            }
            if (out_jump_len >= 262144) {
                f_jump = std::async(std::launch::async, [&]() {
                    ByteVec r = bsc_parallel_compress(buf_jump.data(), out_jump_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_jump);
                    return r;
                });
            }
            if (out_rc_len >= 262144) {
                f_rc = std::async(std::launch::async, [&]() {
                    ByteVec r = bsc_parallel_compress(buf_rc.data(), out_rc_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_rc);
                    return r;
                });
            }
        } else {
            aux_thr = std::thread([&]() {
                try {
                    c_call = bsc_parallel_compress(buf_call.data(), out_call_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_call);
                    c_jump = bsc_parallel_compress(buf_jump.data(), out_jump_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_jump);
                    c_rc   = bsc_parallel_compress(buf_rc.data(), out_rc_len, 3, 0, 0, 1, 0.0);
                    ByteVec().swap(buf_rc);
                } catch (...) {
                    aux_err = std::current_exception();
                }
            });
        }
        c_main = g_fast_mode
            ? lzma_parallel_compress(buf_main.data(), out_main_len, 8, 64, 16, (out_main_len > 2 * 1024 * 1024 ? 4 : 2), 3, 0, 2, 5, main_scale)
            : lrm_lzma2_compress(buf_main.data(), out_main_len, 48, 64, 24, 3, 0, 2, 6, main_scale, &buf_main, false);
        ByteVec().swap(buf_main);
        if (aux_thr.joinable()) {
            aux_thr.join();
            if (aux_err) std::rethrow_exception(aux_err);
        } else {
            c_call = f_call.valid() ? f_call.get() : bsc_parallel_compress(buf_call.data(), out_call_len, 3, 0, 0, 1, 0.0);
            ByteVec().swap(buf_call);
            c_jump = f_jump.valid() ? f_jump.get() : bsc_parallel_compress(buf_jump.data(), out_jump_len, 3, 0, 0, 1, 0.0);
            ByteVec().swap(buf_jump);
            c_rc   = f_rc.valid() ? f_rc.get() : bsc_parallel_compress(buf_rc.data(), out_rc_len, 3, 0, 0, 1, 0.0);
            ByteVec().swap(buf_rc);
        }
    } else {
        {
            SuppressProgress sp;
            c_call = bsc_parallel_compress(buf_call.data(), out_call_len, 3, 0, 0, 1);
            ByteVec().swap(buf_call);
            c_jump = bsc_parallel_compress(buf_jump.data(), out_jump_len, 3, 0, 0, 1);
            ByteVec().swap(buf_jump);
            c_rc   = bsc_parallel_compress(buf_rc.data(), out_rc_len, 3, 0, 0, 1);
            ByteVec().swap(buf_rc);
        }
        c_main = g_fast_mode
            ? lzma_parallel_compress(buf_main.data(), out_main_len, 8, 64, 16, (out_main_len > 2 * 1024 * 1024 ? 4 : 2), 3, 0, 2, 5, main_scale)
            : lrm_lzma2_compress(buf_main.data(), out_main_len, 48, 64, 24, 3, 0, 2, 6, main_scale, &buf_main, false);
        ByteVec().swap(buf_main);
    }

    size_t header_size = 4 + 8 + 16;
    size_t total_size = header_size + c_main.size() + c_call.size() + c_jump.size() + c_rc.size();

    ByteVec container(total_size);
    uint8_t* ptr = container.data();
    std::memcpy(ptr, "P86C", 4); ptr += 4;
    uint64_t orig_sz = (uint64_t)len;
    std::memcpy(ptr, &orig_sz, 8); ptr += 8;

    uint32_t szs[4] = { (uint32_t)c_main.size(), (uint32_t)c_call.size(), (uint32_t)c_jump.size(), (uint32_t)c_rc.size() };
    std::memcpy(ptr, szs, 16); ptr += 16;

    std::memcpy(ptr, c_main.data(), c_main.size()); ptr += c_main.size();
    ByteVec().swap(c_main);
    std::memcpy(ptr, c_call.data(), c_call.size()); ptr += c_call.size();
    ByteVec().swap(c_call);
    std::memcpy(ptr, c_jump.data(), c_jump.size()); ptr += c_jump.size();
    ByteVec().swap(c_jump);
    std::memcpy(ptr, c_rc.data(), c_rc.size()); ptr += c_rc.size();
    ByteVec().swap(c_rc);

    return container;
}

inline ByteVec exec_x86_decompress(const uint8_t* src, size_t len) {
    if (len >= 4 && std::memcmp(src, "PLZM", 4) == 0) {
        return lzma_parallel_decompress(src, len);
    }
    if (len >= 4 && std::memcmp(src, "PLZ2", 4) == 0) {
        return lzma2_parallel_decompress(src, len);
    }
    if (len < 28) throw std::runtime_error("Invalid X86 container: too short");
    if (std::memcmp(src, "P86C", 4) != 0) throw std::runtime_error("Invalid X86 container magic");

    uint64_t orig_size = 0;
    std::memcpy(&orig_size, src + 4, 8);

    uint32_t szs[4];
    std::memcpy(szs, src + 12, 16);

    size_t header_size = 28;
    if (header_size + szs[0] + szs[1] + szs[2] + szs[3] > len) throw std::runtime_error("Invalid X86 container truncated");

    const uint8_t* ptr = src + header_size;
    ByteVec main_buf, call_buf, jump_buf, rc_buf;
    if (orig_size >= 512ULL * 1024 && omp_get_max_threads() > 1) {
        const uint8_t* aux_ptr = ptr + szs[0];
        const bool par_call = (omp_get_max_threads() >= 4) && (szs[1] >= 262144);
        const bool par_jump = (omp_get_max_threads() >= 4) && (szs[2] >= 262144);
        const bool par_rc   = (omp_get_max_threads() >= 4) && (szs[3] >= 262144);
        if (par_call || par_jump || par_rc) {
            std::exception_ptr err_call, err_jump, err_rc, err_rem;
            std::thread t_call, t_jump, t_rc, t_rem;
            if (par_call) {
                t_call = std::thread([&]() {
                    try { call_buf = bsc_parallel_decompress(aux_ptr, szs[1]); }
                    catch (...) { err_call = std::current_exception(); }
                });
            }
            if (par_jump) {
                t_jump = std::thread([&]() {
                    try { jump_buf = bsc_parallel_decompress(aux_ptr + szs[1], szs[2]); }
                    catch (...) { err_jump = std::current_exception(); }
                });
            }
            if (par_rc) {
                t_rc = std::thread([&]() {
                    try { rc_buf = bsc_parallel_decompress(aux_ptr + szs[1] + szs[2], szs[3]); }
                    catch (...) { err_rc = std::current_exception(); }
                });
            }
            if (!par_call || !par_jump || !par_rc) {
                t_rem = std::thread([&]() {
                    g_tl_decode_threads = 1;
                    try {
                        if (!par_call) call_buf = bsc_parallel_decompress(aux_ptr, szs[1]);
                        if (!par_jump) jump_buf = bsc_parallel_decompress(aux_ptr + szs[1], szs[2]);
                        if (!par_rc)   rc_buf   = bsc_parallel_decompress(aux_ptr + szs[1] + szs[2], szs[3]);
                    } catch (...) { err_rem = std::current_exception(); }
                    g_tl_decode_threads = 0;
                });
            }
            main_buf = lzma_auto_decompress(ptr, szs[0]);
            if (t_call.joinable()) t_call.join();
            if (t_jump.joinable()) t_jump.join();
            if (t_rc.joinable()) t_rc.join();
            if (t_rem.joinable()) t_rem.join();
            if (err_call) std::rethrow_exception(err_call);
            if (err_jump) std::rethrow_exception(err_jump);
            if (err_rc) std::rethrow_exception(err_rc);
            if (err_rem) std::rethrow_exception(err_rem);
        } else {
            std::exception_ptr aux_err;
            std::thread aux_thr([&]() {
                g_tl_decode_threads = 1;
                try {
                    call_buf = bsc_parallel_decompress(aux_ptr, szs[1]);
                    jump_buf = bsc_parallel_decompress(aux_ptr + szs[1], szs[2]);
                    rc_buf   = bsc_parallel_decompress(aux_ptr + szs[1] + szs[2], szs[3]);
                } catch (...) {
                    aux_err = std::current_exception();
                }
                g_tl_decode_threads = 0;
            });
            main_buf = lzma_auto_decompress(ptr, szs[0]);
            aux_thr.join();
            if (aux_err) std::rethrow_exception(aux_err);
        }
    } else {
        const uint8_t* aux_ptr = ptr + szs[0];
        main_buf = lzma_auto_decompress(ptr, szs[0]);
        call_buf = bsc_parallel_decompress(aux_ptr, szs[1]);
        jump_buf = bsc_parallel_decompress(aux_ptr + szs[1], szs[2]);
        rc_buf   = bsc_parallel_decompress(aux_ptr + szs[1] + szs[2], szs[3]);
    }

    ByteVec out(orig_size);
    CBcj2Dec dec;
    Bcj2Dec_Init(&dec);
    dec.bufs[BCJ2_STREAM_MAIN] = main_buf.data();
    dec.lims[BCJ2_STREAM_MAIN] = main_buf.data() + main_buf.size();
    dec.bufs[BCJ2_STREAM_CALL] = call_buf.data();
    dec.lims[BCJ2_STREAM_CALL] = call_buf.data() + call_buf.size();
    dec.bufs[BCJ2_STREAM_JUMP] = jump_buf.data();
    dec.lims[BCJ2_STREAM_JUMP] = jump_buf.data() + jump_buf.size();
    dec.bufs[BCJ2_STREAM_RC]   = rc_buf.data();
    dec.lims[BCJ2_STREAM_RC]   = rc_buf.data() + rc_buf.size();
    dec.dest = out.data();
    dec.destLim = out.data() + orig_size;

    SRes d_res = Bcj2Dec_Decode(&dec);
    if (d_res != SZ_OK) throw std::runtime_error("Bcj2Dec_Decode failed");

    return out;
}

// SPARC Executable Compression / Decompression via Bra SPARC + LZMA
inline ByteVec exec_sparc_compress(const uint8_t* src, size_t len, int dict_mb = 4, int fb = 64, int mc = 16, double prog_scale = 1.0) {
    ByteVec buf(src, src + len);
    size_t aligned_len = len & ~size_t(3);
    if (aligned_len > 0) {
        if (!prism::gpu::PrismGpu::instance().sparc_bcj_enc(buf.data(), aligned_len, 0)) {
            z7_BranchConv_SPARC_Enc(buf.data(), aligned_len, 0);
        }
    }
    ByteVec lz_comp = lzma_parallel_compress(buf.data(), buf.size(), dict_mb, fb, mc, 0, 0, 2, 2, 5, prog_scale);

    ByteVec container(4 + lz_comp.size());
    std::memcpy(container.data(), "PSPC", 4);
    std::memcpy(container.data() + 4, lz_comp.data(), lz_comp.size());
    return container;
}

inline ByteVec exec_arm64_compress(const uint8_t* src, size_t len, int dict_mb = 16, int fb = 64, int mc = 24, double prog_scale = 1.0) {
    ByteVec buf(src, src + len);
    size_t aligned_len = len & ~size_t(3);
    if (aligned_len > 0) {
        if (!prism::gpu::PrismGpu::instance().arm64_bcj_enc(buf.data(), aligned_len, 0)) {
            z7_BranchConv_ARM64_Enc(buf.data(), aligned_len, 0);
        }
    }
    ByteVec lz_comp = lrm_lzma2_compress(buf.data(), buf.size(), dict_mb, fb, mc, 0, 2, 2, 6, prog_scale);

    ByteVec container(4 + lz_comp.size());
    std::memcpy(container.data(), "PA64", 4);
    std::memcpy(container.data() + 4, lz_comp.data(), lz_comp.size());
    return container;
}

inline ByteVec exec_sparc_decompress(const uint8_t* src, size_t len) {
    if (len < 4) throw std::runtime_error("Invalid SPARC/ARM64 container: too short");
    if (std::memcmp(src, "PA64", 4) == 0) {
        ByteVec out = lzma_auto_decompress(src + 4, len - 4);
        size_t aligned_len = out.size() & ~size_t(3);
        if (aligned_len > 0) {
            if (!prism::gpu::PrismGpu::instance().arm64_bcj_dec(out.data(), aligned_len, 0)) {
                z7_BranchConv_ARM64_Dec(out.data(), aligned_len, 0);
            }
        }
        return out;
    }
    if (std::memcmp(src, "PSPC", 4) != 0) throw std::runtime_error("Invalid SPARC container magic");

    ByteVec out = lzma_parallel_decompress(src + 4, len - 4);
    size_t aligned_len = out.size() & ~size_t(3);
    if (aligned_len > 0) {
        if (!prism::gpu::PrismGpu::instance().sparc_bcj_dec(out.data(), aligned_len, 0)) {
            z7_BranchConv_SPARC_Dec(out.data(), aligned_len, 0);
        }
    }
    return out;
}

} // namespace codecs
} // namespace prism

#endif // PRISM_CODECS_HPP
