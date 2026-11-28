#pragma once
#include "platform/storage/sql.hpp"
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace labchat::platform {
// Committed messages remain recoverable through inbox/history if live delivery
// falls behind. Bound both event count and bytes; never block a writer on I/O.
class EventQueue {
  public:
    using Emit = std::function<void(Id, const Json &, bool)>;
    EventQueue();
    ~EventQueue();
    void stop();
    void set_emit(Emit emit);
    void post(Id uid, Json event, bool broadcast = true);
  private:
    struct Event { Id uid; Json data; std::size_t bytes; bool broadcast; };
    void loop();
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Event> queue_;
    std::size_t bytes_{0}, dropped_{0};
    bool stopping_{false};
    Emit emit_;
    std::thread thread_;
};
}
