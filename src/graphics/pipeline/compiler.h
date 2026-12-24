// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace xboxone::era::graphics {
// Reference 1401a8cd0 ("Azimuth pipelines"): a bounded pool builds the PSOs a replayed command list will
// need while the worker records its draws in order, waiting only for the pipeline of its next draw.
class PipelineCompiler {
public:
    explicit PipelineCompiler(unsigned threads=0) : count_(threads ? threads : std::clamp(std::thread::hardware_concurrency()/2,1u,8u)) {}
    ~PipelineCompiler() {stop();}
    void stop() {
        {std::lock_guard lock(mutex_);stopping_=true;}
        wake_.notify_all();for(auto& thread:threads_)thread.join();
        threads_.clear();tasks_.clear();
    }
    void post(std::function<void()> task) {
        std::lock_guard lock(mutex_);
        if(threads_.empty())for(unsigned i=0;i<count_;++i)
            threads_.emplace_back([this] {run();});
        tasks_.push_back(std::move(task));wake_.notify_one();
    }
private:
    void run() {
        for(;;) {
            std::function<void()> task;
            {std::unique_lock lock(mutex_);wake_.wait(lock,[this] {return stopping_ || !tasks_.empty();});if(stopping_)return;task=std::move(tasks_.front());tasks_.pop_front();}
            task();
        }
    }
    const unsigned count_;std::mutex mutex_;std::condition_variable wake_;std::deque<std::function<void()>> tasks_;std::vector<std::thread> threads_;bool stopping_=false;
};
}
