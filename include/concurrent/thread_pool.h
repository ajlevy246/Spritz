// thread_pool.h - minimal FIFO worker pool for the concurrent BVH work.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <vector>

// A small fixed-size pool of worker threads executing submitted jobs FIFO.
//
// - submit(batch) enqueues a batch of independent jobs.
// - wait() blocks until every job submitted before the call has finished.
// - The destructor stops the pool after finishing already-queued jobs and
//   joins every worker.
//
// The submitting thread is the one expected to wait (as in the refit algorithms).
class ThreadPool {
public:
    explicit ThreadPool(unsigned n);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Enqueue a batch of jobs.
    void submit(std::vector<std::function<void()>> batch);

    // Block until all previously submitted jobs have completed.
    void wait();

    std::size_t worker_count() const { return workers.size(); }

private:
    void worker_loop();

    std::vector<std::thread> workers;
    std::queue<std::function<void()>> queue_;
    std::mutex mtx;
    std::condition_variable cv; // signaled on submit, job completion, and stop
    std::exception_ptr first_error;
    bool stop = false;
    std::size_t pending = 0; // jobs submitted but not yet completed
};