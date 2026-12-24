// SPDX-License-Identifier: BSD-3-Clause
// What the title wrote to its memory, as Windows noted it. One question costs microseconds and every submission renews
// thousands of them, so other threads ask ahead: a submission mostly uses the memory that its fellow of the frame before
// did.
#pragma once
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace xboxone::era::graphics::original {
class WriteWatch {
public:
    static constexpr std::uint64_t part_bytes = 65536, parts = 32, cluster_bytes = part_bytes * parts;
    struct Cluster { // neighbours are asked about together
        std::uint64_t address = 0, bytes = 0;
    private:
        friend class WriteWatch;
        std::atomic<std::uint64_t> asked{0}, answered{0}; // rounds; they differ while a thread asks
        std::atomic<std::uint32_t> written{0};            // parts, until the reader takes them
        std::uint64_t taken = 0, listed = 0;
    };
    WriteWatch() { for (auto& helper : helpers_) helper = std::thread([this] { help(); }); }
    ~WriteWatch() {
        stopping_ = true;
        ++posted_; posted_.notify_all();
        for (auto& helper : helpers_) helper.join();
    }
    WriteWatch(const WriteWatch&) = delete;
    WriteWatch& operator=(const WriteWatch&) = delete;

    // The rest belongs to the thread that reads the commands. A round: the title may have written since the last one.
    void begin(std::uint64_t round) {
        auto next = std::make_shared<Round>();
        next->number = round;
        const auto expect = [&](const std::vector<Cluster*>& clusters) { for (Cluster* const c : clusters) if (c->listed != round) { c->listed = round; next->clusters.push_back(c); } };
        if (frame_.size() >= 1024) frame(); // nothing is shown
        const std::size_t at = frame_.size();
        frame_.push_back(std::exchange(used_, {}));
        for (std::size_t i = at + 1; i < at + 3 && i < last_frame_.size(); ++i) expect(last_frame_[i]);
        expect(frame_.back());
        if (next->clusters.empty()) return;
        { const std::lock_guard lock(guard_); round_ = std::move(next); }
        ++posted_; posted_.notify_all();
    }
    void frame() { last_frame_ = std::exchange(frame_, {}); }
    // The parts written since they were last taken, as bits.
    std::uint32_t take(Cluster& c, std::uint64_t round) {
        if (c.taken == round) return 0;
        used_.push_back(&c);
        while (!ask(c, round)) YieldProcessor();
        c.taken = round;
        return c.written.exchange(0, std::memory_order_relaxed);
    }
    void forget(Cluster* first, std::size_t count) { // before their memory goes away
        { const std::lock_guard lock(guard_); round_ = nullptr; }
        while (busy_.load(std::memory_order_acquire)) YieldProcessor();
        const auto leave = [&](std::vector<Cluster*>& from) { std::erase_if(from, [&](Cluster* c) { return c >= first && c < first + count; }); };
        leave(used_);
        for (auto& round : frame_) leave(round);
        for (auto& round : last_frame_) leave(round);
    }

private:
    struct Round { std::uint64_t number = 0; std::vector<Cluster*> clusters; std::atomic<std::size_t> next{0}; };
    // Whether the round has its answer. An answer still on its way holds what a second question would no longer find.
    static bool ask(Cluster& c, std::uint64_t round) {
        std::uint64_t idle = c.answered.load(std::memory_order_acquire);
        if (idle >= round) return true;
        if (!c.asked.compare_exchange_strong(idle, round, std::memory_order_acq_rel)) return false;
        std::array<void*, cluster_bytes / 4096> pages;
        std::uint32_t found = 0;
        for (std::size_t room = 32;; room = pages.size()) { // most memory has nothing new, and more room takes longer
            ULONG_PTR count = room; DWORD unit = 0;
            if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(c.address), c.bytes, pages.data(), &count, &unit)) { found = ~0u; break; }
            for (std::size_t i = 0; i < count; ++i) found |= 1u << ((reinterpret_cast<std::uint64_t>(pages[i]) - c.address) / part_bytes);
            if (count < room) break;
        }
        c.written.fetch_or(found, std::memory_order_relaxed);
        c.answered.store(round, std::memory_order_release);
        return true;
    }
    void help() {
        for (std::uint64_t seen = 0; !stopping_;) {
            posted_.wait(seen);
            seen = posted_;
            std::shared_ptr<Round> round;
            { const std::lock_guard lock(guard_); if ((round = round_)) busy_.fetch_add(1, std::memory_order_relaxed); }
            if (!round) continue;
            for (std::size_t i; posted_.load(std::memory_order_relaxed) == seen && (i = round->next.fetch_add(1, std::memory_order_relaxed)) < round->clusters.size();) (void)ask(*round->clusters[i], round->number);
            busy_.fetch_sub(1, std::memory_order_release);
        }
    }
    std::vector<Cluster*> used_; // in this round, in order; then by rounds
    std::vector<std::vector<Cluster*>> frame_, last_frame_;
    std::mutex guard_;
    std::shared_ptr<Round> round_;
    std::atomic<std::uint64_t> posted_{0};
    std::atomic<unsigned> busy_{0};
    std::atomic<bool> stopping_{false};
    std::array<std::thread, 3> helpers_;
};
} // namespace xboxone::era::graphics::original
