// async_builder.cpp

#include "concurrent/async_builder.h"

#include <stdexcept>
#include <utility>

AsyncBuilder::AsyncBuilder(SceneStore& store) : store_(store) {
    // Start the worker
    worker_ = std::thread([this] { builder_loop(); });
}

AsyncBuilder::~AsyncBuilder() {
    shutdown();
}

void AsyncBuilder::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
        pending_ = Request{}; // discard pending requests.
        has_pending_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

std::uint64_t AsyncBuilder::request(std::vector<Vec3> vertices,
                                    std::vector<TriangularFace> faces,
                                    Material* material) {
    std::uint64_t generation;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (stop_) {
            throw std::runtime_error(
                "AsyncBuilder::request: builder is shut down");
        }
        generation = ++latest_generation_;
        if (has_pending_) {
            // Discarded request wasn't yet started, but count it anyway.
            ++discarded_;
        }
        pending_.generation = generation;
        pending_.vertices = std::move(vertices);
        pending_.faces = std::move(faces);
        pending_.material = material;
        has_pending_ = true; // replace any request that hasn't yet started.
    }
    // Notify every waiting thread (wait_idle() and wait_building()).
    cv_.notify_all();
    return generation;
}

void AsyncBuilder::wait_idle() {
    std::unique_lock<std::mutex> lk(mtx_);
    cv_.wait(lk, [this] { return !busy_ && !has_pending_; });
}

void AsyncBuilder::wait_building(std::uint64_t generation) {
    std::unique_lock<std::mutex> lk(mtx_);
    // This guards against the case where the build has somehow finished before
    // we called here, so we don't wait forever.
    cv_.wait(lk, [this, generation] {
        return building_gen_ == generation || done_gen_ >= generation || stop_;
    });
}

std::uint64_t AsyncBuilder::published_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return published_;
}

std::uint64_t AsyncBuilder::discarded_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return discarded_;
}

std::uint64_t AsyncBuilder::latest_generation() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return latest_generation_;
}

void AsyncBuilder::builder_loop() {
    for (;;) {
        Request req;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [this] { return stop_ || has_pending_; });
            if (stop_) {
                return; // pending requests have already been discarded by shutdown()
            }
            req = std::move(pending_);
            pending_ = Request{};
            has_pending_ = false;
            busy_ = true;
            building_gen_ = req.generation;
            cv_.notify_all(); // wake wait_building() observers
        }

        // Eager BVH build from the builder thread.
        std::shared_ptr<MeshVersion> version;
        try {
            version = std::make_shared<MeshVersion>(
                std::move(req.vertices), std::move(req.faces), req.material);
        } catch (...) {
            version.reset();
        }

        {
            std::unique_lock<std::mutex> lk(mtx_);
            busy_ = false;
            building_gen_ = 0;
            done_gen_ = req.generation;
            // Publish the construction only if this is still the latest generation
            // (and no shutdown has started). Otherwise just discard the result,
            // since a more recent version has been requested.
            const bool obsolete = req.generation < latest_generation_;
            if (version && !obsolete && !stop_) {
                store_.publish(std::move(version));
                ++published_;
            } else {
                ++discarded_;
            }
            cv_.notify_all(); // wake wait_idle()/wait_building() observers
        }
    }
}