// thread_pool.cpp

#include "concurrent/thread_pool.h"

ThreadPool::ThreadPool(unsigned n) {
    if (n == 0) {
        throw std::invalid_argument("ThreadPool needs at least one worker");
    }

    workers.reserve(n);
    for (unsigned i = 0; i < n; ++i) {
        workers.emplace_back([this] { worker_loop(); });
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lock(mtx);
        stop = true;
    }
    cv.notify_all();
    // join all finishing workers
    for (std::thread& w : workers) {
        w.join();
    }
}

void ThreadPool::submit(std::vector<std::function<void()>> batch) {
    if (batch.empty()) return;

    {
        std::lock_guard<std::mutex> lock(mtx);
        pending += batch.size();
        for (std::function<void()>& job : batch) {
            queue_.push(std::move(job));
        }
    }
    cv.notify_all();
}

void ThreadPool::wait() {
    std::unique_lock<std::mutex> lock(mtx);
    cv.wait(lock, [this] { return pending == 0; });

    if (first_error) {
        // just throw the exception once
        std::exception_ptr e = first_error;
        first_error = nullptr;
        lock.unlock();
        std::rethrow_exception(e);
    }
}

void ThreadPool::worker_loop() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait(lock, [this] { return stop || !queue_.empty(); });
            if (queue_.empty()) return; // stopping and drained: exit
            job = std::move(queue_.front());
            queue_.pop();
        }

        try {
            job();
        } catch (...) {
            // Store the first exception and keep running
            std::lock_guard<std::mutex> lock(mtx);
            if (!first_error) first_error = std::current_exception();
        }

        {
            std::lock_guard<std::mutex> lock(mtx);
            --pending;
        }
        cv.notify_all();
    }
}