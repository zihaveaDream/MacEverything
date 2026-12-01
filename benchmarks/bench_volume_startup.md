# 外接卷索引启动性能验证

该基准默认创建 20,000 个 10 字节文件，分在 100 个目录中。通过 `VolumeProvider` 将临时目录作为一块卷，数据库保存在另一个临时目录。它只读写自己用 `mkdtemp` 创建的目录，结束时自动清理，不扫描实际磁盘。

在仓库根目录编译（下面使用 Apple Silicon Homebrew；其他安装位置可替换 `RE2_BENCH_PREFIX`）：

```sh
RE2_BENCH_PREFIX=/opt/homebrew
mkdir -p build/benchmarks
clang++ -std=c++20 -O2 -pthread -fobjc-arc -fblocks \
  -IMacEverything/Core -I"$RE2_BENCH_PREFIX/include" \
  -L"$RE2_BENCH_PREFIX/lib" -lre2 \
  -framework Foundation -framework CoreServices \
  MacEverything/Core/*.cpp MacEverything/Core/VolumeIndexManager.mm \
  benchmarks/bench_volume_startup.mm -o build/benchmarks/bench_volume_startup
./build/benchmarks/bench_volume_startup 20000
```

运行需要允许使用 macOS FSEvents 的正常本地权限环境。某些命令沙盒会使 `FSEventStreamStart` 失败并触发回退扫描，所得重新连接耗时不能代表正常增量启动。此基准不是默认单元测试的一部分。

输出为 `key=value`，时间单位是毫秒，大小单位是字节。`initial_start_ms` 测量首次 `start()` 到 `waitForIdle()` 的扫描、建索引和持久化；`offline_load_ms` 在原挂载路径实际不存在时重新创建 manager 并加载数据库；`reconnect_start_ms` 记录重新连接启动；`unchanged_reconcile_ms` 主动调用 `rebuildOnlineVolumes()` 核对完全相同的目录树。

最终检查必须同时满足：

- 首次和离线加载都有 20,100 条记录（20,000 个文件 + 100 个目录）。
- 无变化核对前后 `recordCount` 不变，不额外追加记录或 tombstone。
- WAL 字节数不变。
- 无变化核对和离线重启都不改变索引快照文件的纳秒级修改时间。
- `checks_passed=1`，进程退出码为 `0`。

FSEvents 启动回放会在单独步骤等待完成，不计入同步 `start+waitForIdle` 的计时。为减少测量噪声，完成启动回放后停止实时监听。磁盘缓存不会清空，所有 manager 生命周期在同一个进程内依次执行；离线加载数据代表热文件缓存条件下的索引恢复，不是冷磁盘读取。峰值内存包括文件准备、索引重建以及该进程的所有前序步骤。

## 本次验证结果

2026-09-05，本地 macOS 正常权限环境，`clang++ -O2`，20,000 个文件、100 个目录：

| 指标 | 本次结果 |
| --- | ---: |
| 测试文件准备（不计入启动耗时） | 1,098.433 ms |
| 首次扫描、建索引、写入快照 | 240.337 ms |
| 硬盘不在原路径时加载离线索引 | 13.293 ms |
| 重新连接后 `start+waitForIdle` | 41.143 ms |
| 对相同内容再次主动核对 | 27.382 ms |
| 索引快照大小 | 2,014,620 bytes |
| 进程峰值内存 | 41.062 MiB |

首次与离线加载均保留 **20,100 条有效记录**。无变化核对前后，包含 tombstone 的 `recordCount` 与 `liveRecordCount` 都是 **20,100**，WAL 都是 **8 bytes**（仅文件头），没有新增记录、tombstone 或 WAL 数据。快照修改时间始终为 `1788542315.142873932`；离线重启也没有重写快照。最终 `checks_passed=1`，退出码为 `0`。

这是一次有文件缓存的本地样本，不代表所有外接硬盘的吞吐；文件枚举速度会受到设备、连接方式与其他系统负载影响。
