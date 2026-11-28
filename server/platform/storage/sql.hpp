#pragma once
#include "storage/storage.hpp"
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace labchat::platform {
using Json = nlohmann::json;
using Id = std::uint64_t;
struct Error : std::runtime_error {
    std::string code;
    Error(std::string code_, std::string message)
        : std::runtime_error(std::move(message)), code(std::move(code_)) {}
};
struct SqlError : Error {
    unsigned mysql_code;
    explicit SqlError(unsigned code)
        : Error(code == 1062 ? "CONFLICT" : "DATABASE_ERROR", "数据库操作失败，请稍后重试"),
          mysql_code(code) {}
};
inline void require(bool condition, const char *code, const char *message) {
    if (!condition)
        throw Error(code, message);
}
class Sql {
  public:
    explicit Sql(storage::DatabaseConfig config);
    class Connection {
      public:
        Connection(storage::MySqlConnectionPool &pool, bool transaction);
        ~Connection();
        std::vector<std::vector<std::string>> query(const std::string &sql);
        std::uint64_t exec(const std::string &sql);
        std::string quote(std::string_view value);
        Id last_id() const;
        void commit();

      private:
        storage::MySqlConnectionPool::Lease lease_;
        bool transaction_;
    };
    Connection connect(bool transaction = false) { return Connection(pool_, transaction); }
    void migrate();

  private:
    storage::MySqlConnectionPool pool_;
};
inline Id number(const std::string &value) { return value.empty() ? 0 : std::stoull(value); }
inline std::string idstr(Id id) { return std::to_string(id); }
std::vector<std::string> platform_schema();
} // namespace labchat::platform
