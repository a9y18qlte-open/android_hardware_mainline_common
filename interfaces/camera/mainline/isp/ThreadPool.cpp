/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/ThreadPool.h"

#include <algorithm>

namespace aidl::android::hardware::camera::mainline {

ThreadPool::ThreadPool(unsigned threads) {
    if (threads == 0) threads = std::max(std::thread::hardware_concurrency(), 1u);
    for (unsigned i = 1; i < threads; ++i) workers_.emplace_back([this] { Work(); });
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lock(lock_);
        stopping_ = true;
    }
    start_.notify_all();
    for (auto& worker : workers_) worker.join();
}

void ThreadPool::Drain() {
    for (int index = next_.fetch_add(1); index < count_; index = next_.fetch_add(1)) {
        (*task_)(index);
    }
}

void ThreadPool::Run(int count, const std::function<void(int)>& task) {
    if (count <= 0) return;
    if (workers_.empty() || count == 1) {
        for (int i = 0; i < count; ++i) task(i);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(lock_);
        task_ = &task;
        count_ = count;
        next_ = 0;
        running_ = static_cast<int>(workers_.size());
        ++generation_;
    }
    start_.notify_all();
    Drain();
    std::unique_lock<std::mutex> lock(lock_);
    done_.wait(lock, [&] { return running_ == 0; });
    task_ = nullptr;
}

void ThreadPool::Work() {
    uint64_t seen = 0;
    while (true) {
        {
            std::unique_lock<std::mutex> lock(lock_);
            start_.wait(lock, [&] { return stopping_ || generation_ != seen; });
            if (stopping_) return;
            seen = generation_;
        }
        Drain();
        {
            std::lock_guard<std::mutex> lock(lock_);
            --running_;
        }
        done_.notify_all();
    }
}

}  // namespace aidl::android::hardware::camera::mainline
