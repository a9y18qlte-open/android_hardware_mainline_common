/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace aidl::android::hardware::camera::mainline {

// Worker threads that run the tasks of one job at a time. Tasks are handed
// out one by one, so faster cores take more of them.
class ThreadPool {
  public:
    // 0: one thread per CPU.
    explicit ThreadPool(unsigned threads = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Runs task(0) ... task(count - 1) and returns when all are done. The
    // calling thread works on them too.
    void Run(int count, const std::function<void(int)>& task);

    unsigned threads() const { return static_cast<unsigned>(workers_.size()) + 1; }

  private:
    void Work();
    void Drain();

    std::vector<std::thread> workers_;
    std::mutex lock_;
    std::condition_variable start_;
    std::condition_variable done_;
    bool stopping_ = false;
    uint64_t generation_ = 0;
    const std::function<void(int)>* task_ = nullptr;
    int count_ = 0;
    std::atomic<int> next_{0};
    int running_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
