// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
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
        enqueue(std::forward<F>(operation),payload_bytes,false);
    }
    template<class F> auto submit(F&& operation,std::size_t payload_bytes=0) -> std::future<std::invoke_result_t<F>> {
        using Result=std::invoke_result_t<F>;
        auto task=std::make_shared<std::packaged_task<Result()>>(std::forward<F>(operation));
        auto result=task->get_future();
        post([task=std::move(task)]() noexcept {(*task)();},payload_bytes);
        return result;
    }
    template<class F> auto invoke(F&& operation) -> std::invoke_result_t<F> {
        return invoke(std::forward<F>(operation),[]() noexcept {});
    }
    template<class F,class Ready> auto invoke(F&& operation,Ready&& on_published) -> std::invoke_result_t<F> {
        static_assert(std::is_nothrow_invocable_v<Ready&>);
        if(on_worker())return std::forward<F>(operation)();
        using Result=std::invoke_result_t<F>;
        using Storage=std::conditional_t<std::is_void_v<Result>,unsigned char,
            std::conditional_t<std::is_reference_v<Result>,std::add_pointer_t<Result>,Result>>;
        std::optional<Storage> result;
        std::exception_ptr error;
        // The producer's result and callable stay live through the consumer's
        // release of this sequence, including destruction of the packet.
        const auto target=enqueue([&]() noexcept {
            try {
                if constexpr(std::is_void_v<Result>)std::forward<F>(operation)();
                else if constexpr(std::is_reference_v<Result>) {
                    auto&& value=std::forward<F>(operation)();
                    result.emplace(std::addressof(value));
                } else result.emplace(std::forward<F>(operation)());
            } catch(...) {error=std::current_exception();}
        },0,true);
        on_published();
        for(auto done=completed_.load(std::memory_order_acquire);done<target;done=completed_.load(std::memory_order_acquire))
            completed_.wait(done,std::memory_order_acquire);
        if(error)std::rethrow_exception(error);
        if constexpr(std::is_reference_v<Result>)return static_cast<Result>(**result);
        else if constexpr(!std::is_void_v<Result>)return std::move(*result);
    }
private:
    // 1401bf540/1401bf790/1401bf9e0: ordered packets in reusable 64 KiB
    // chunks. Fixed host slots keep the consumer's in-flight object stable
    // while the next 256 packets are admitted, including across wraparound.
    struct alignas(16) Packet {
        alignas(16) std::byte storage[240];
        void (*consume)(void*) noexcept;
        std::uint32_t bytes;
        bool synchronous;
    };
    static constexpr std::size_t capacity=256;
    using Chunk=std::array<Packet,capacity>;
    static_assert(sizeof(Chunk)==65536);
    std::unique_ptr<Chunk[]> chunks_{new Chunk[2]};
    Packet& packet(std::uint64_t index) noexcept {return chunks_[(index/capacity)%2][index%capacity];}
    template<class F> std::uint64_t enqueue(F&& operation,std::size_t bytes,bool synchronous) {
        using Task=std::decay_t<F>;
        if(bytes>payload_capacity)throw std::length_error("graphics payload exceeds stream capacity");
        if constexpr(sizeof(Task)>sizeof(Packet::storage) || alignof(Task)>alignof(Packet) ||
                     !std::is_nothrow_constructible_v<Task,F&&>) {
            auto owned=std::make_unique<Task>(std::forward<F>(operation));
            return enqueue([task=std::move(owned)]() noexcept {(*task)();},bytes,synchronous);
        } else {
            std::unique_lock lock(mutex_);
            space_.wait(lock,[&] {return closing_ || (published_-taken_<capacity && bytes<=payload_capacity-payload_bytes_);});
            if(closing_)throw std::runtime_error("graphics stream is closing");
            const bool wake=published_==taken_;
            auto& slot=packet(published_);
            std::construct_at(reinterpret_cast<Task*>(slot.storage),std::forward<F>(operation));
            slot.consume=[](void* data) noexcept {
                auto* task=static_cast<Task*>(data);
                (*task)();
                std::destroy_at(task);
            };
            slot.bytes=static_cast<std::uint32_t>(bytes);
            slot.synchronous=synchronous;
            payload_bytes_+=bytes;
            const auto target=++published_;
            lock.unlock();
            if(wake)ready_.notify_one();
            return target;
        }
    }
    void run() {
        worker_thread_=true;
        for(;;) {
            Packet* call=nullptr;
            bool done=false;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock,[this] {return closing_ || drain_requested_ || taken_!=published_;});
                if(drain_requested_)drain_requested_=false;
                else if(taken_!=published_)call=&packet(taken_++);
                else done=true;
            }
            if(!call) {if(drain_)drain_();if(done)return;continue;}
            space_.notify_one();
            call->consume(call->storage);
            if(call->bytes) {
                {std::lock_guard lock(mutex_);payload_bytes_-=call->bytes;}
                space_.notify_all();
            }
            // 1401c11c0: a single consumer retires commands in issue order.
            completed_.store(taken_,std::memory_order_release);
            if(call->synchronous)completed_.notify_all();
        }
    }
    std::mutex mutex_;
    inline static thread_local bool worker_thread_=false;
    std::condition_variable ready_,space_;
    std::uint64_t published_=0,taken_=0;
    std::atomic<std::uint64_t> completed_{0};
    std::size_t payload_bytes_=0;
    bool closing_=false;
    bool drain_requested_=false;
    std::function<void()> drain_;
    std::thread worker_;
};
}
