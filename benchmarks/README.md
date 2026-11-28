> 最新改造与复测：[并发优化前后对照](OPTIMIZATION-2026-11-18.md)：逐项改造读取、会话摘要、异步分区批量写入、连接路由和全局背压，增加可选共享会话与跨实例投递。128 并发混合业务从 658.59 提升到 4284.01 QPS，30 秒持续负载 4114.43 QPS；包含真实投递/落库核对、回归测试和新火焰图。复测脚本为 `scripts/optimization_probe.py`。
>
> 改造前诊断：[当前并发与增长瓶颈](GROWTH-2026-11-18.md)：21 轮真实业务测试，定位单线程写入、业务线程等待、历史查询放大及未读统计随数据增长退化；包含配置对照、CPU 火焰图和隔离压测脚本 `scripts/growth_probe.py`。
>
> [网关有界连接池与排队修复](GATEWAY-POOL-2026-11-11.md)：同机前后对照，32/64 并发失败率从 43.81%/79.31% 降至 0；覆盖到 256 并发及 60 秒持续负载，消息投递与落库一致。复测程序为 `scripts/gateway_pool_bench.py`。
>
> 更完整的历史容量分析见 [并发容量、原版对照与性能瓶颈](CAPACITY-2026-11-10.md)。`scripts/capacity_suite.py` 自动启动隔离服务，覆盖 HTTP/TCP 并发、消息到达和落库复核、历史/会话/群聊专项、密码登录、原版对照和新 CPU 火焰图；`--connections-only` 验证 1000 个独立账号实时连接。较早的平台混合业务结果仍见 [2026-11-10 报告](REPORT-2026-11-10.md)。下文为历史记录，旧 TCP 客户端不能直接用于平台 v2。

# LabChat 压测与火焰图

本页保存连接池改造前的历史测试记录；2026-10-29 的同机 A/B 实测与新瓶颈分析见 [本轮报告](REPORT-2026-10-29.md)。历史脚本与火焰图已归入 `historical/`。早期压测器将聊天发送帧计为请求量，因此历史 QPS 不直接与本轮“完成且核对落库”的 QPS 比较。

## 环境与启动

使用已有 Release 二进制，关闭外部依赖连接，使用内存兼容存储：

```bash
LABCHAT_IO_SHARDS=16 LABCHAT_IO_QUEUE_CAPACITY=65536 \
LABCHAT_MYSQL_HOST=127.0.0.1 LABCHAT_MYSQL_PORT=1 \
LABCHAT_REDIS_HOST=127.0.0.1 LABCHAT_REDIS_PORT=1 \
./build/server/labchat 19999
```

压测客户端为 `scripts/loadgen.py`，建立认证连接并持续发送协议心跳：

```bash
python3 benchmarks/historical/scripts/loadgen.py --clients 200 --duration 120 \
  --warmup 2 --batch 1 --prefix profile1
```

该样本发送并收到 `5,855,400` 帧，约 `48,795 req/s`。另一轮干净的 60 秒复核中，`top` 观测到服务进程瞬时 CPU 为 `660%~675%`，即约 6.6 到 6.75 个逻辑核；采样期间保持 200 个客户端连接。这里的百分比是 Linux `top` 的进程 CPU 百分比，24 vCPU 主机的整机理论上限为 2400%。

为增加 CPU 负载而不依赖队列堆积，另有 100 个连接携带 4 KiB 合法 JSON 的心跳样本：

```bash
python3 benchmarks/historical/scripts/loadgen.py --clients 100 --duration 90 \
  --warmup 2 --batch 1 --payload-bytes 4096 --prefix profile-json
```

该样本保持约 `48,858 req/s`，服务进程瞬时 CPU 为 `746%~750%`，连接保持为 101 条。

## 火焰图

- `historical/flamegraphs/labchat-flamegraph.svg`：心跳稳态，20 秒 `cpu-clock` 采样，2,759 个样本，perf 报告显示丢失样本为 0。
- `historical/flamegraphs/labchat-json-flamegraph.svg`：4 KiB JSON 心跳稳态，20 秒采样，5,388 个样本，perf 报告显示丢失样本为 0。
- `historical/flamegraphs/labchat-chat-flamegraph.svg`：大厅聊天广播压力样本，7,824 个样本，用于观察业务广播路径。
- `historical/flamegraphs/*-hotspots.txt`：按调用栈聚合的热点明细。
- 原始 `perf.data`、`perf.script` 和 `folded` 中间文件已清理，只保留 SVG 火焰图和热点摘要。

## 主要瓶颈

心跳稳态的自耗时主要集中在线程同步：`pthread_mutex_lock` 11.92%、`pthread_mutex_unlock` 7.58%、futex 等待 6.71%。调用关系显示它们来自 `WorkerPool` 的任务队列、`UringExecutor` 的 Operation 生命周期，以及每次收发都经过的 `OperationPool`/CQE 恢复路径。对应代码见 `server/io/worker_pool.cpp`、`server/io/operation.cpp`、`server/io/uring_executor.cpp` 和 `server/chat/relay.cpp` 的 `client_loop`/`writer_loop`。

4 KiB JSON 样本进一步显示协议解析是 CPU 密集路径：`parse_json_object` 包含耗时 50.13%，其 `parse_string` 占 36.84%，`valid_utf8` 占 22.38%。对应实现见 `server/protocol/protocol.cpp:232` 和 `server/protocol/protocol.cpp:358`；优化方向是减少每帧临时 `unordered_map`/`std::string` 分配，并在协议层避免对已验证输入重复做完整 UTF-8 扫描。

聊天样本的包含耗时主要在 `handle_chat_impl` 89.62%、`deliver_message` 71.41%、`message_body` 57.17%；其中 `json_string_field` 24.28%、`json_quote` 20.76%，并伴随明显的字符串分配和每个收件人的 `enqueue_frame`。对应代码在 `server/chat/relay.cpp:140`、`server/chat/relay.cpp:158`、`server/chat/relay.cpp:641` 和 `server/chat/relay.cpp:767`。

聊天广播的扇出会快速触发服务设计中的有界队列背压；该样本用于定位广播路径，不作为无丢失吞吐基准。心跳样本用于 CPU/执行器基准。

## 真实业务与后端压测

这轮测试使用 WSL 网关上的真实依赖：MySQL `172.29.192.1:3308`、Redis
`172.29.192.1:6379`。服务启动时输出 `mysql-compatible schema (C API enabled)`。
压测器为 `scripts/business_loadgen.py`，初始化阶段覆盖注册、登录、好友申请和接受、建群、入群、群邀请和接受；稳态阶段混合执行用户搜索、好友列表、好友申请列表、群列表、群邀请列表、私聊、群聊、聊天历史和心跳。

启动服务：

```bash
LABCHAT_IO_SHARDS=16 LABCHAT_IO_QUEUE_CAPACITY=65536 \
LABCHAT_MYSQL_HOST=172.29.192.1 LABCHAT_MYSQL_PORT=3308 \
LABCHAT_MYSQL_USER=root LABCHAT_MYSQL_PASSWORD="$MYSQL_PASSWORD" \
LABCHAT_REDIS_HOST=172.29.192.1 LABCHAT_REDIS_PORT=6379 \
LABCHAT_REDIS_PASSWORD="$REDIS_PASSWORD" \
./build/server/labchat 19999
```

修正后的混合业务 32 连接、60 秒：

```bash
python3 benchmarks/historical/scripts/business_loadgen.py --clients 32 --duration 60 \
  --prefix bizfinal --response-timeout 5
```

结果为 `21,848` 个客户端请求帧，约 `364 req/s`；服务端返回 `70,397` 个帧，约 `1,173 delivered frames/s`，其中包含群聊扇出。主要查询操作 p95 约 `353~450 ms`，p99 最高约 `687 ms`；注册 p95 约 `1.92 s`，登录 p95 约 `0.78 s`。服务进程在该轮观察到约 `6%` CPU，说明瓶颈主要是后端等待而不是 CPU。

96 连接群聊高并发档、45 秒：

```bash
python3 benchmarks/historical/scripts/business_loadgen.py --clients 96 --duration 45 \
  --prefix bizchat --response-timeout 5 --chat-heavy
```

该档进入有界输出队列背压，稳定连接的群聊发送约 `252 req/s`，聊天历史 p95 约 `2.96 s`，部分连接因超时/背压退出；服务指标曾记录单个分片 `queue_high_watermark=65537`、`rejected=27291`。它是容量边界测试，不是无错误吞吐基线。服务进程采样约 `8~11%` CPU，仍未把 24 vCPU 主机打满，说明真实业务首先被 MySQL 等待和消息扇出拖慢。

真实业务火焰图：

- `historical/flamegraphs/labchat-business-flamegraph.svg`：32 连接混合业务，280 个 CPU 样本，丢失样本为 0。
- `historical/flamegraphs/labchat-business-final-flamegraph.svg`：包含群邀请/接受流程的最终 32 连接混合业务样本，117 个 CPU 样本，丢失样本为 0。
- `historical/flamegraphs/labchat-business-chat-flamegraph.svg`：96 连接群聊高并发，977 个 CPU 样本，丢失样本为 0。

群聊火焰图的主要 CPU 热点是 `pthread_mutex_lock` 11.36%、
`pthread_mutex_unlock` 9.21%、`deliver_message` 包含耗时 16.58%、
`message_body` 11.57%、`json_quote` 5.32%，以及 `malloc/free` 和
`UringExecutor::submit`。这对应每个收件人重复生成消息 JSON、分配帧字符串、加输出队列锁并提交写操作。

需要区分测试含义：当前 `Database` 启动时从 MySQL 加载状态，写操作执行 MySQL SQL，但大多数查询操作读取进程内 map；Redis 主要在登录/断开时更新在线状态，聊天消息不会每次访问 Redis。因此这是真实 MySQL/Redis 配置下的业务压测，但还不是“每个读请求都命中 MySQL/Redis”的数据库基准。`Database` 只有一个 MySQL 连接，并在持有数据库互斥锁时执行 SQL，数据库线程池不能把这些写入真正并行化；这正是查询 p95 上升而服务 CPU 仍低的主要原因。
