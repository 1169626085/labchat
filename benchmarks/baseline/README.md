# 改造前服务端基线

`source/` 保存 2026-10-29 连接池与多锁改造前的服务端源码，用于本次 A/B 测试。`storage.cpp`、`storage.hpp` 和 `main.cpp` 从本机此前会话记录的文件输出恢复；其余 C++ 文件取自改造后的工作目录，因为这轮改造没有改动这些模块。`CMakeLists.txt` 仅调整依赖包相对路径、去掉新连接池源文件和测试目标，以便独立构建。帧解码头文件统一为 `frame_decoder.hpp`，内容未变。

从项目根目录构建：

```bash
cmake -S benchmarks/baseline/source -B build/baseline -DCMAKE_BUILD_TYPE=Release
cmake --build build/baseline -j
```

该基线仍使用单个 MySQL 连接及保护全部存储状态的一把互斥锁。它用于与 `build/server/labchat` 在同机、同负载下比较；`benchmarks/historical/` 中更早的数字使用了不同压测器，不能直接作为本次提升百分比的分母。

上传仓库前已清除历史源码中的密码默认值。运行时通过 `LABCHAT_MYSQL_PASSWORD`、`LABCHAT_REDIS_PASSWORD` 提供自己的凭据；并发模型与存储逻辑保留用于对照。
