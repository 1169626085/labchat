#include "platform/core/service.hpp"
#include "conversation_key.hpp"
#include <cstdio>
#include <map>
#include <set>

namespace labchat::platform {
namespace {
Json failure(std::exception_ptr exception) {
    try { std::rethrow_exception(exception); }
    catch (const Error &e) {
        return {{"ok", false}, {"error", {{"code", e.code}, {"message", e.what()}}}};
    } catch (const Json::exception &) {
        return {{"ok", false}, {"error", {{"code", "BAD_REQUEST"}, {"message", "字段类型或格式不正确"}}}};
    } catch (...) {
        return {{"ok", false}, {"error", {{"code", "INTERNAL"}, {"message", "请求处理失败"}}}};
    }
}
std::string id_list(const std::set<Id> &ids) {
    std::string result;
    for (auto id : ids) { if (!result.empty()) result += ','; result += idstr(id); }
    return result;
}
}
void Service::enqueue_send(Id uid, const Json &p, const std::string &token, Completion completion) {
    const auto key = required_text(p, "conversation", 80);
    auto job = std::make_shared<PendingSend>();
    job->uid = uid;
    job->params = p;
    job->token = token;
    job->completion = std::move(completion);
    job->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    {
        std::lock_guard lock(send_mutex_);
        require(!send_stopping_ && send_outstanding_ < queue_capacity_, "BUSY", "消息写入队列已满，请稍后重试");
        send_queues_[std::hash<std::string>{}(key) % send_queues_.size()].push_back(job);
        ++send_outstanding_;
    }
    send_ready_.notify_all();
}
void Service::batch_loop(std::size_t partition) {
    std::uint64_t batches = 0, total = 0;
    std::size_t largest = 0;
    auto &queue = send_queues_[partition];
    for (;;) {
        std::vector<std::shared_ptr<PendingSend>> jobs;
        {
            std::unique_lock lock(send_mutex_);
            send_ready_.wait(lock, [&] { return send_stopping_ || !queue.empty(); });
            if (queue.empty() && send_stopping_) return;
            if (!send_stopping_ && queue.size() < batch_size_ && batch_wait_ms_)
                send_ready_.wait_for(lock, std::chrono::milliseconds(batch_wait_ms_), [&] {
                    return send_stopping_ || queue.size() >= batch_size_;
                });
            while (!queue.empty() && jobs.size() < batch_size_) {
                if (!jobs.empty() && queue.front()->isolated) break;
                jobs.push_back(std::move(queue.front()));
                queue.pop_front();
                if (jobs.back()->isolated) break;
            }
        }
        std::vector<Json> responses(jobs.size());
        std::vector<std::pair<Id, Json>> events;
        bool isolate = false;
        for (unsigned attempt = 0; ; ++attempt) {
            try {
                auto db = sql_.connect(true);
                std::set<Id> senders, groups;
                std::vector<bool> valid(jobs.size(), false);
                for (std::size_t i = 0; i < jobs.size(); ++i) {
                    try {
                        auto &job = *jobs[i];
                        require(std::chrono::steady_clock::now() < job.deadline, "BUSY", "等待消息写入超时，请稍后重试");
                        require(authenticate(job.token) == job.uid, "SESSION_EXPIRED", "登录已失效");
                        senders.insert(job.uid);
                        const auto key = required_text(job.params, "conversation", 80);
                        const auto ids = parse_conversation(key);
                        if (key.starts_with("g:") && ids.size() == 1) groups.insert(ids[0]);
                        valid[i] = true;
                    } catch (...) { responses[i] = failure(std::current_exception()); }
                }
                std::unordered_map<Id, Json> profiles;
                if (!senders.empty())
                    for (const auto &r : db.query("SELECT id,username,COALESCE(email,''),kind,nickname,bio,COALESCE(owner_id,0),"
                            "paused,COALESCE(avatar_id,'') FROM lc_accounts WHERE id IN(" + id_list(senders) + ") ORDER BY id FOR UPDATE"))
                        profiles.emplace(number(r[0]), profile_row(r));
                if (!groups.empty())
                    db.query("SELECT id FROM lc_groups WHERE id IN(" + id_list(groups) + ") ORDER BY id FOR UPDATE");
                SendContext context;
                std::vector<PreparedSend> prepared;
                prepared.reserve(jobs.size());
                std::vector<PreparedSend *> results(jobs.size(), nullptr), writes;
                std::map<std::pair<Id, std::string>, PreparedSend *> dedupe;
                for (std::size_t i = 0; i < jobs.size(); ++i) {
                    if (!valid[i]) continue;
                    try {
                        const auto &job = *jobs[i];
                        require(authenticate(job.token) == job.uid, "SESSION_EXPIRED", "登录已失效");
                        require(profiles.contains(job.uid), "NOT_FOUND", "账号不存在");
                        require(!profiles.at(job.uid)["paused"].get<bool>(), "ACCESS_PAUSED", "通信接入已暂停");
                        auto client = required_text(job.params, "client_id", 80);
                        if (auto it = dedupe.find({job.uid, client}); it != dedupe.end()) {
                            require(it->second->key == job.params["conversation"].get<std::string>(), "CONFLICT", "客户端消息编号已用于另一会话");
                            results[i] = it->second;
                        } else {
                            prepared.push_back(prepare_send(db, job, profiles.at(job.uid), context));
                            auto *m = &prepared.back();
                            dedupe[{job.uid, client}] = m;
                            results[i] = m;
                            if (m->result.is_null()) writes.push_back(m);
                        }
                    } catch (const SqlError &) { throw; }
                    catch (...) { responses[i] = failure(std::current_exception()); }
                }
                events.clear();
                persist_sends(db, writes, events);
                db.commit();
                for (std::size_t i = 0; i < jobs.size(); ++i)
                    if (results[i]) responses[i] = {{"ok", true}, {"data", results[i]->result}};
                ++batches;
                total += jobs.size();
                largest = std::max(largest, jobs.size());
                if (batches % 100 == 0)
                    std::fprintf(stderr, "platform_message_batches=%llu messages=%llu max_batch=%zu writer=%zu\n",
                        static_cast<unsigned long long>(batches), static_cast<unsigned long long>(total), largest, partition);
                break;
            } catch (const SqlError &e) {
                // SQL collations may consider two distinct client-id strings
                // equal. Roll back first, then resolve each item independently
                // so one collision cannot fail unrelated valid sends.
                if (e.mysql_code == 1062 && jobs.size() > 1) {
                    isolate = true;
                    events.clear();
                    break;
                }
                if (attempt < 2 && (e.mysql_code == 1213 || e.mysql_code == 1205)) {
                    events.clear();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1 + attempt));
                    continue;
                }
                const auto response = failure(std::current_exception());
                for (auto &item : responses) item = response;
                events.clear();
                break;
            } catch (...) {
                const auto response = failure(std::current_exception());
                for (auto &item : responses) item = response;
                events.clear();
                break;
            }
        }
        if (isolate) {
            std::lock_guard lock(send_mutex_);
            for (auto it = jobs.rbegin(); it != jobs.rend(); ++it) {
                (*it)->isolated = true;
                queue.push_front(*it);
            }
            send_ready_.notify_all();
            continue;
        }
        for (auto &[uid, event] : events) {
            try { notify(uid, "message.created", std::move(event)); }
            catch (...) { std::fprintf(stderr, "committed message live notification failed; inbox recovery available\n"); }
        }
        {
            std::lock_guard lock(send_mutex_);
            send_outstanding_ -= jobs.size();
        }
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            try { jobs[i]->completion(std::move(responses[i])); }
            catch (...) { std::fprintf(stderr, "message completion callback failed\n"); }
        }
    }
}
} // namespace labchat::platform
