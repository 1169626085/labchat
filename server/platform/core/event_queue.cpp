#include "event_queue.hpp"
#include <cstdio>

namespace labchat::platform {
EventQueue::EventQueue() : thread_([this] { loop(); }) {}
EventQueue::~EventQueue() { stop(); }
void EventQueue::stop() {
    { std::lock_guard lock(mutex_); stopping_ = true; }
    ready_.notify_all();
    if (thread_.joinable()) thread_.join();
}
void EventQueue::set_emit(Emit emit) { std::lock_guard lock(mutex_); emit_ = std::move(emit); }
void EventQueue::post(Id uid, Json event, bool broadcast) {
    auto bytes = event.dump().size();
    {
        std::lock_guard lock(mutex_);
        if (stopping_ || queue_.size() >= 16384 || bytes_ + bytes > 16 * 1024 * 1024) {
            if (++dropped_ == 1 || dropped_ % 1000 == 0)
                std::fprintf(stderr, "live_event_queue_dropped=%zu; clients can recover persisted messages from inbox\n", dropped_);
            return;
        }
        bytes_ += bytes;
        queue_.push_back({uid, std::move(event), bytes, broadcast});
    }
    ready_.notify_one();
}
void EventQueue::loop() {
    for (;;) {
        Event event;
        Emit emit;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty() && stopping_) return;
            event = std::move(queue_.front()); queue_.pop_front(); bytes_ -= event.bytes;
            emit = emit_;
        }
        try { if (emit) emit(event.uid, event.data, event.broadcast); }
        catch (const std::exception &e) { std::fprintf(stderr, "live event delivery failed: %s\n", e.what()); }
    }
}
}
