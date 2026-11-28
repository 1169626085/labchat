#include "coordinator.hpp"
#include "platform/security/password.hpp"
#include <cstdio>

namespace labchat::platform {
Coordinator::Coordinator(storage::RedisConfig config, std::string name, Receive receive)
    : config_(std::move(config)), prefix_("labchat:cluster:" + name + ":"),
      channel_(prefix_ + "events"), instance_(random_hex(16)), receive_(std::move(receive)),
      subscriber_(config_) {
    subscribe();
    thread_ = std::thread([this] { loop(); });
}
Coordinator::~Coordinator() { stopping_ = true; thread_.join(); }
RedisReply Coordinator::command(const std::vector<std::string> &parts) const {
    struct Local { std::string instance; std::unique_ptr<RedisConnection> connection; };
    thread_local Local client;
    if (client.instance != instance_) {
        client.connection = std::make_unique<RedisConnection>(config_);
        client.instance = instance_;
    }
    return client.connection->command(parts);
}
Id Coordinator::authenticate(const std::string &digest) const {
    auto reply = command({"GET", prefix_ + "session:" + digest});
    require(!reply.nil, "SESSION_EXPIRED", "登录已失效，请重新登录");
    return number(reply.text);
}
void Coordinator::issue(Id uid, const std::string &digest) {
    command({"EVAL",
        "local old=redis.call('GET',KEYS[1]); if old then redis.call('DEL',ARGV[1]..old) end; "
        "redis.call('SET',KEYS[1],ARGV[2],'EX',604800); "
        "redis.call('SET',ARGV[1]..ARGV[2],ARGV[3],'EX',604800); return 1",
        "1", prefix_ + "active:" + idstr(uid), prefix_ + "session:", digest, idstr(uid)});
}
void Coordinator::revoke(Id uid) {
    command({"EVAL", "local old=redis.call('GET',KEYS[1]); if old then redis.call('DEL',ARGV[1]..old) end; "
        "redis.call('DEL',KEYS[1]); return 1", "1", prefix_ + "active:" + idstr(uid), prefix_ + "session:"});
}
void Coordinator::publish(Id uid, const Json &event) {
    command({"PUBLISH", channel_, Json{{"source", instance_}, {"uid", uid}, {"event", event}}.dump()});
}
void Coordinator::subscribe() {
    auto reply = subscriber_.command({"SUBSCRIBE", channel_});
    require(reply.items.size() == 3 && reply.items[0].text == "subscribe",
            "CACHE_UNAVAILABLE", "无法订阅跨实例消息");
}
void Coordinator::loop() {
    auto ping = std::chrono::steady_clock::now();
    while (!stopping_) {
        try {
            if (subscriber_.readable(100)) {
                auto reply = subscriber_.receive();
                if (reply.items.size() == 3 && reply.items[0].text == "message") {
                    auto payload = Json::parse(reply.items[2].text);
                    if (payload.value("source", std::string{}) != instance_)
                        receive_(payload.at("uid").get<Id>(), payload.at("event"));
                }
            }
            if (std::chrono::steady_clock::now() - ping > std::chrono::milliseconds(500)) {
                // A message can arrive before the PONG; handle that next loop.
                auto reply = subscriber_.command({"PING"});
                if (reply.items.size() == 3 && reply.items[0].text == "message") {
                    auto payload = Json::parse(reply.items[2].text);
                    if (payload.value("source", std::string{}) != instance_)
                        receive_(payload.at("uid").get<Id>(), payload.at("event"));
                }
                ping = std::chrono::steady_clock::now();
            }
        } catch (const std::exception &) {
            std::fprintf(stderr, "cluster subscription disconnected; reconnecting\n");
            receive_(0, {{"event", "cluster.disconnected"}, {"data", Json::object()}});
            subscriber_.close();
            while (!stopping_) {
                try { subscribe(); break; }
                catch (...) { std::this_thread::sleep_for(std::chrono::milliseconds(250)); }
            }
        }
    }
}
}
