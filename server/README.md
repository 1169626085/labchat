# C++ 服务端

当前业务入口为 `platform/core/service.cpp`，网络入口为 `chat/relay.cpp`。注册、好友、群、消息和附件分别位于 `platform/` 下对应目录；底层协程与 io_uring 在 `io/`。

编译和配置见[根目录说明](../README.md)，接口见[平台文档](../docs/平台使用与接口.md)。此版本要求实际 MySQL，不再以内存后端启动新平台。

MySQL 连接池默认 8 个连接，数据库任务线程默认 8 个。消息进入有界队列，由独立线程把最多 100 条消息放在同一事务提交，最多等待 5 ms；每条消息使用保存点隔离业务校验失败，连接或 SQL 故障则回滚整批。发送成功和推送都在提交之后。这里是多条 INSERT 合并事务，尚未把所有不同业务写入转换成一条 SQL。实际批次受并发请求数和任务线程数限制，不保证每次凑满 100 条。

`platform/storage/schema.cpp` 定义新表，`platform/storage/sql.cpp` 负责版本迁移。`schema/mysql.sql` 与 `storage/storage.cpp` 保留旧版兼容资料/测试能力；主程序不再实例化旧 Database 业务对象。

```bash
ctest --test-dir build/server --output-on-failure
```

真实 MySQL 迁移与进程重启测试使用 `tests/platform_migration.py`，必须给出空的、名称以 `_test` 结尾的测试库。不会使用生产数据库做测试。
