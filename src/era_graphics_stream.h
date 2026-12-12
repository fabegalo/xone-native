// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace xboxone::era {
// Reference 1401bf790/1401bf9e0/1401c11c0: publish, consume in order, drain before destruction.
class GraphicsCallStream {
public:
    static constexpr std::size_t payload_capacity=64u<<20;
    explicit GraphicsCallStream(std::function<void()> drain={}):drain_(std::move(drain)),worker_([this] {run();}) {}
    GraphicsCallStream(const GraphicsCallStream&)=delete;
    GraphicsCallStream& operator=(const GraphicsCallStream&)=delete;
    ~GraphicsCallStream() {
        {
            std::lock_guard lock(mutex_);
            closing_=true;
        }
        ready_.notify_all();space_.notify_all();
        worker_.join();
    }
    bool on_worker() const {return std::this_thread::get_id()==worker_.get_id();}
    static bool on_any_worker() {return worker_thread_;}
    std::thread::native_handle_type native_handle() {return worker_.native_handle();}
    // CPU observers wake the existing consumer without waiting for queue space.
    void request_drain() {
        {std::lock_guard lock(mutex_);drain_requested_=true;}
        ready_.notify_one();
    }
    // Packets whose errors are handled by the worker need no promise or future.
    template<class F> void post(F&& operation,std::size_t payload_bytes=0) {
        static_assert(std::is_nothrow_invocable_v<std::decay_t<F>&>);
        if(payload_bytes>payload_capacity)throw std::length_error("graphics payload exceeds stream capacity");
        Call call{std::forward<F>(operation),payload_bytes};
        bool wake;
        {
            std::unique_lock lock(mutex_);
            space_.wait(lock,[this,payload_bytes] {return closing_ || (calls_.size()<256 && payload_bytes<=payload_capacity-payload_bytes_);});
            if(closing_)throw std::runtime_error("graphics stream is closing");
            wake=calls_.empty();
            calls_.push_back(std::move(call));payload_bytes_+=payload_bytes;
        }
        if(wake)ready_.notify_one();
    }
    template<class F> auto submit(F&& operation,std::size_t payload_bytes=0) -> std::future<std::invoke_result_t<F>> {
        using Result=std::invoke_result_t<F>;
        auto task=std::make_shared<std::packaged_task<Result()>>(std::forward<F>(operation));
        auto result=task->get_future();
        post([task=std::move(task)]() noexcept {(*task)();},payload_bytes);
        return result;
    }
    template<class F> auto invoke(F&& operation) -> std::invoke_result_t<F> {
        if(on_worker())return std::forward<F>(operation)();
        return submit(std::forward<F>(operation)).get();
    }
private:
    struct Call {std::function<void()> operation;std::size_t bytes=0;};
    void run() {
        worker_thread_=true;
        for(;;) {
            Call call;
            bool drain=false,done=false;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock,[this] {return closing_ || drain_requested_ || !calls_.empty();});
                if(drain_requested_) {drain_requested_=false;drain=true;}
                else if(!calls_.empty()) {call=std::move(calls_.front());calls_.pop_front();}
                else {drain=true;done=true;}
            }
            space_.notify_one();
            if(drain) {if(drain_)drain_();if(done)return;}
            else {
                call.operation();
                call.operation={}; // Release captured inputs before admitting another large payload.
                if(call.bytes) {
                    {std::lock_guard lock(mutex_);payload_bytes_-=call.bytes;}
                    space_.notify_all();
                }
            }
        }
    }
    std::mutex mutex_;
    inline static thread_local bool worker_thread_=false;
    std::condition_variable ready_,space_;
    std::deque<Call> calls_;
    std::size_t payload_bytes_=0;
    bool closing_=false;
    bool drain_requested_=false;
    std::function<void()> drain_;
    std::thread worker_;
};
}
