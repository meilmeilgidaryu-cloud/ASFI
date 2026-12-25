#pragma once

#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <queue>
#include <cstdint>

namespace sfs {

// Lightweight fixed-worker pool for voice-parallel rendering.
// Jobs are void() callables; wait() blocks until the current batch finishes.
class ThreadPool {
public:
    explicit ThreadPool(size_t numWorkers = 0) {
        if (numWorkers == 0) {
            numWorkers = std::thread::hardware_concurrency();
            if (numWorkers == 0) numWorkers = 4;
            // leave one core for audio callback / OS
            if (numWorkers > 2) --numWorkers;
        }
        stop_ = false;
        remaining_ = 0;
        workers_.reserve(numWorkers);
        try {
            for (size_t i = 0; i < numWorkers; ++i)
                workers_.emplace_back([this] { workerLoop(); });
        } catch (...) {
            // A partially constructed std::thread vector cannot be destroyed
            // while it still contains joinable threads. Stop and join every
            // worker already created before propagating the creation failure.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stop_.store(true, std::memory_order_release);
            }
            cv_.notify_all();
            for (auto& worker : workers_)
                if (worker.joinable())
                    worker.join();
            throw;
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_)
            if (t.joinable()) t.join();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    size_t size() const noexcept { return workers_.size(); }
    size_t failedJobs() const noexcept {
        return failedJobs_.load(std::memory_order_relaxed);
    }

    void enqueue(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push(std::move(job));
            ++remaining_;
        }
        cv_.notify_one();
    }

    // Wait until all currently queued jobs complete
    void wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        doneCv_.wait(lock, [this] { return remaining_ == 0 && queue_.empty(); });
    }

private:
    void workerLoop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop();
            }
            try {
                if (job) job();
            } catch (...) {
                // A job must not terminate the worker thread. Always account
                // for its completion below so wait() cannot remain blocked.
                failedJobs_.fetch_add(1, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (remaining_ > 0) --remaining_;
                if (remaining_ == 0 && queue_.empty())
                    doneCv_.notify_all();
            }
        }
    }

    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable doneCv_;
    std::atomic<bool> stop_{false};
    std::atomic<size_t> failedJobs_{0};
    size_t remaining_ = 0;
};

} // namespace sfs
