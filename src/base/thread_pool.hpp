// Fixed-size worker pool with a FIFO job queue.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mn {

class ThreadPool {
public:
    ThreadPool(size_t threads, std::string name);
    ~ThreadPool();  // drains queued jobs, then joins
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void submit(std::function<void()> job);
    size_t queued() const;
    size_t size() const { return workers_.size(); }

private:
    void run();
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> jobs_;
    std::vector<std::thread> workers_;
    bool stop_ = false;
    std::string name_;
};

// Names the calling thread (shows in debuggers and profilers).
void set_current_thread_name(const std::string& name);

}  // namespace mn
