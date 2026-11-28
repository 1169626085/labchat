#include "operation.hpp"

namespace labchat::coro {

void Operation::reset() {
    std::lock_guard lock(state_mutex);
    kind = OperationKind::Recv;
    executor = nullptr;
    continuation = {};
    fd = -1;
    buffer = nullptr;
    length = 0;
    flags = 0;
    address = nullptr;
    address_length = nullptr;
    timeout_seconds = 0;
    timeout = {};
    result = 0;
    main_result = 0;
    timeout_result = 0;
    main_done = false;
    timeout_done = false;
    timed_out = false;
    resume_posted = false;
    resume_finished = false;
    active_registered = false;
    released = false;
    main_tag = {this, false};
    timeout_tag = {this, true};
}

OperationPool::OperationPool(std::size_t capacity) {
    storage_.reserve(capacity);
    free_.reserve(capacity);
    for (std::size_t i = 0; i < capacity; ++i) {
        auto operation = std::make_unique<Operation>();
        operation->reset();
        free_.push_back(operation.get());
        storage_.push_back(std::move(operation));
    }
}

Operation* OperationPool::acquire() {
    Operation* operation = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (free_.empty())
            return nullptr;
        operation = free_.back();
        free_.pop_back();
    }
    operation->reset();
    return operation;
}

void OperationPool::release(Operation* operation) {
    if (!operation)
        return;
    operation->reset();
    std::lock_guard lock(mutex_);
    free_.push_back(operation);
}

}  // namespace labchat::coro
