#include "base/thread_pool.hpp"

#include "base/encoding.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace mn {

void set_current_thread_name(const std::string& name) {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), utf8_to_wide(name).c_str());
#else
    pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());
#endif
}

ThreadPool::ThreadPool(size_t threads, std::string name) : name_(std::move(name)) {
    if (threads == 0) threads = 1;
    workers_.reserve(threads);
    for (size_t i = 0; i < threads; ++i) {
        workers_.emplace_back([this, i] {
            set_current_thread_name(name_ + "-" + std::to_string(i));
            run();
        });
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) t.join();
}

void ThreadPool::submit(std::function<void()> job) {
    {
        std::lock_guard lk(mu_);
        jobs_.push_back(std::move(job));
    }
    cv_.notify_one();
}

size_t ThreadPool::queued() const {
    std::lock_guard lk(mu_);
    return jobs_.size();
}

void ThreadPool::run() {
    while (true) {
        std::function<void()> job;
        {
            std::unique_lock lk(mu_);
            cv_.wait(lk, [&] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;  // stop_ and drained
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        job();
    }
}

}  // namespace mn
