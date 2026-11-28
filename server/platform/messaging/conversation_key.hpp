#pragma once
#include "platform/storage/sql.hpp"
#include <charconv>

namespace labchat::platform {
inline std::vector<Id> parse_conversation(const std::string &key) {
    std::vector<Id> ids;
    std::size_t start = 2;
    while (start < key.size()) {
        auto end = key.find(':', start);
        if (end == std::string::npos) end = key.size();
        Id id{};
        auto r = std::from_chars(key.data() + start, key.data() + end, id);
        if (r.ec != std::errc{} || r.ptr != key.data() + end || !id) return {};
        ids.push_back(id);
        start = end + 1;
    }
    return ids;
}
}
