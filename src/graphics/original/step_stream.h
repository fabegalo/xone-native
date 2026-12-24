// SPDX-License-Identifier: BSD-3-Clause
// Steps written by one thread and carried out by another, in the same order and with nothing left out.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace xboxone::era::graphics::original {
// The player has called() and answer(): something else its thread must do between two steps.
template <class Player> class StepStream {
public:
    ~StepStream() { stop(); }
    void start(Player player) { player_ = std::move(player); thread_ = std::thread([this] { play(); }); }
    void stop() { // after playing what was written
        if (!thread_.joinable()) return;
        publish();
        { const std::lock_guard lock(guard_); stopping_ = true; }
        wake_.notify_one();
        thread_.join();
    }
    // What was written so far may be played. Long lists are handed over in pieces, so both threads work at once.
    void publish() {
        if (!chunk_ || !chunk_->used) return;
        ++published_;
        { const std::lock_guard lock(guard_); full_.push_back(std::move(chunk_)); }
        wake_.notify_one();
    }
    void finish() { // waits until all of it was played
        publish();
        for (std::uint64_t at; (at = played()) < published_;) played_.wait(at, std::memory_order_acquire);
    }
    void call() { { const std::lock_guard lock(guard_); } wake_.notify_one(); } // the player is called()
    std::uint64_t piece() const { return published_ + 1; } // the one being written; done once that many were played
    std::uint64_t played() const { return played_.load(std::memory_order_acquire); }

    // The player calls step(player). What it points to has to last until then.
    template <class Step> void add(Step step) { add(static_cast<const std::byte*>(nullptr), 0, [step = std::move(step)](Player& player, const std::byte*) mutable { step(player); }); }
    // The same with a copy of some items: step(player, items).
    template <class Item, class Step> void add(const Item* items, std::size_t count, Step step) {
        static_assert(std::is_trivially_copyable_v<Item>);
        struct Entry : Head { Step step; };
        constexpr auto items_at = round(sizeof(Entry));
        static_assert(alignof(Item) <= alignment && alignof(Entry) <= alignment);
        const std::size_t bytes = items_at + round(sizeof(Item) * count);
        std::byte* const at = room(bytes);
        if (count) std::memcpy(at + items_at, items, sizeof(Item) * count);
        new (at) Entry{{[](std::byte* self, Player& player) { auto& entry = *std::launder(reinterpret_cast<Entry*>(self)); entry.step(player, reinterpret_cast<const Item*>(self + items_at)); entry.~Entry(); }, bytes}, std::move(step)};
    }

private:
    static constexpr std::size_t alignment = 16, chunk_bytes = 65536;
    static constexpr std::size_t round(std::size_t bytes) { return (bytes + alignment - 1) / alignment * alignment; }
    struct Head { void (*run)(std::byte* self, Player& player); std::size_t bytes; };
    struct Unit { alignas(alignment) std::byte bytes[alignment]; };
    struct Chunk { std::unique_ptr<Unit[]> units; std::size_t size = 0, used = 0; std::byte* data() const { return units[0].bytes; } };

    std::byte* room(std::size_t bytes) {
        if (chunk_ && chunk_->used + bytes > chunk_->size) publish();
        if (!chunk_) {
            { const std::lock_guard lock(guard_); if (bytes <= chunk_bytes && !free_.empty()) { chunk_ = std::move(free_.back()); free_.pop_back(); } }
            if (!chunk_) {
                chunk_ = std::make_unique<Chunk>();
                chunk_->size = bytes > chunk_bytes ? bytes : chunk_bytes;
                chunk_->units = std::make_unique_for_overwrite<Unit[]>(chunk_->size / alignment);
            }
        }
        std::byte* const at = chunk_->data() + chunk_->used;
        chunk_->used += bytes;
        return at;
    }
    void play() {
        std::unique_lock lock(guard_);
        for (;;) {
            wake_.wait(lock, [&] { return stopping_ || !full_.empty() || player_.called(); });
            if (player_.called()) { lock.unlock(); player_.answer(); lock.lock(); continue; }
            if (full_.empty()) return;
            auto chunk = std::move(full_.front());
            full_.pop_front();
            lock.unlock();
            for (std::size_t at = 0; at < chunk->used;) {
                auto* const head = std::launder(reinterpret_cast<Head*>(chunk->data() + at));
                const std::size_t bytes = head->bytes;
                head->run(chunk->data() + at, player_);
                at += bytes;
                if (player_.called()) player_.answer();
            }
            chunk->used = 0;
            played_.fetch_add(1, std::memory_order_release);
            played_.notify_all();
            lock.lock();
            if (chunk->size == chunk_bytes && free_.size() < 256) free_.push_back(std::move(chunk));
        }
    }

    std::mutex guard_;
    std::condition_variable wake_;
    std::deque<std::unique_ptr<Chunk>> full_;
    std::vector<std::unique_ptr<Chunk>> free_;
    std::unique_ptr<Chunk> chunk_; // being written
    std::uint64_t published_ = 0;
    std::atomic<std::uint64_t> played_{0};
    bool stopping_ = false;
    Player player_; // of the thread that plays
    std::thread thread_;
};
} // namespace xboxone::era::graphics::original
