# 本地缓存启动与元数据修复基准

`bench_local_startup.mm` 创建独立 `/private/tmp/maceverything-local-startup-XXXXXX` 目录，只扫描自己生成的文件，不访问用户数据库。默认示例包含 20,000 个 10 字节文件、1,000 个目录，每个目录 20 个文件。文件名循环使用“会议纪要”“项目报告”“照片”并附加唯一数字，覆盖常见汉字重复出现时的拼音索引构建成本。它不是自然文件名分布，结果不能直接外推到整盘索引。

准备阶段从真实文件的 `lstat` 元数据构造缓存，将所有文件的访问时间和修改时间互换，以模拟旧扫描器时间字段错位的缓存；目录元数据保持正确。两种时间显式设为相差约四个月，确保每个文件都需要修复。初始缓存的事件游标为 0，强制走 `ServiceEngine::startIncremental()` 的本地核对流程，避免 FSEvents 历史与系统负载影响可重复性。

每次 `run` 从同一个模板复制出独立缓存，分别测量：

- `repair_cached_ready_ms`：调用启动到缓存加载回调。
- `repair_first_query_ms` / `repair_first_query_ready_ms`：回调内首个“会议纪要”查询自身耗时 / 从启动到查询返回的时间。
- `repair_sync_ms`：启动到同步标志清除，含核对及持久化。
- `repair_all_ready_ms`：启动到同步及 Phase 2 都结束；不会以清除同步状态掩盖仍在构建的索引。
- `unchanged_*`：修复完成后，对完全相同目录再次从持久缓存启动的相应指标。

实时监听、自动维护、内容索引关闭。首轮完成后通过正常持久化 API 写入游标为 0 的独立 checkpoint，使第二轮同样核对目录树；checkpoint 不修改索引快照。所有记录验证和文件哈希均在计时之外进行。一次进程的峰值内存包含该进程内两轮启动，不代表单次启动增量内存。

## 编译与复现

在仓库根目录使用现有的 `third_party/re2`，无需下载依赖：

```sh
mkdir -p build/optimization
clang++ -std=c++20 -O2 -pthread -fblocks -fobjc-arc \
  -IMacEverything/Core -Ithird_party/re2/include -Lthird_party/re2/lib \
  -Wl,-rpath,"$PWD/third_party/re2/lib" -lre2 \
  -framework Foundation -framework CoreServices \
  MacEverything/Core/*.cpp MacEverything/Core/VolumeIndexManager.mm \
  benchmarks/bench_local_startup.mm -o build/optimization/bench_local_startup
build/optimization/bench_local_startup prepare 20000
```

记下 `fixture=` 返回的路径，用同一个路径运行修改前和修改后程序；每个样本的 LABEL 必须不同，避免覆盖已有结果：

```sh
build/optimization/bench_local_startup_before run /private/tmp/maceverything-local-startup-XXXXXX before-1
build/optimization/bench_local_startup run /private/tmp/maceverything-local-startup-XXXXXX after-1
```

输入文件数量限制在 1,000 至 50,000，每轮启动等待上限为 180 秒。`prepare` 和 `run` 不会自动清理，方便相同语料重复对比。所有样本完成后运行：

```sh
build/optimization/bench_local_startup cleanup /private/tmp/maceverything-local-startup-XXXXXX
```

最终必须退出 0 并打印 `checks_passed=1`。每轮都会验证全部文件的时间、大小、inode 和设备号与 `lstat` 一致，验证无重复或缺失，验证 `hyjy` 查询返回全部“会议纪要”记录，并要求无变化重启不改变记录总数、有效记录数、WAL 内容或索引快照的字节数、哈希和纳秒级修改时间。

这是热文件缓存下的启动实验；不清空系统文件缓存，也不代表冷磁盘读取速度。多次比较建议交替运行两个版本，并保留完整输出及样本中位数。

## 2026-09-08 本机结果

使用 `clang++ -O2`，对同一份 20,000 文件 / 1,000 目录语料交替运行修改前和修改后各三次。修改前使用本轮优化开始时保存的工作区 Core 快照（已经包含扫描器时间字段顺序修正），修改后包含延后 Phase 2、汉字拼音首字母缓存等本轮修改。这是工作区优化前后比较，不是两个已发布版本的直接比较。

| 指标（毫秒，三次中位数） | 修改前 | 修改后 |
| --- | ---: | ---: |
| 旧缓存修复：首个查询返回 | 6.551 | 6.006 |
| 旧缓存修复：同步及 Phase 2 全部完成 | 1,790.834 | 330.463 |
| 无变化重启：首个查询返回 | 4.817 | 4.970 |
| 无变化重启：同步完成 | 31.119 | 28.710 |
| 无变化重启：同步及 Phase 2 全部完成 | 354.522 | 64.485 |
| 进程峰值内存（MiB，中位数） | 94.906 | 79.203 |

在此语料下，包含 Phase 2 的旧缓存修复总耗时下降 **81.5%**，无变化重启总耗时下降 **81.8%**。首个普通查询仍约 5–7 ms 返回，没有等待同步全部结束。耗时包含 Core 启动及索引工作，不包含 SwiftUI 窗口创建，也不能据此预测用户整盘同步的绝对秒数。

每次旧缓存修复总耗时分别为：修改前 **1,842.301 / 1,789.890 / 1,790.834 ms**，修改后 **462.843 / 330.463 / 299.612 ms**；无变化重启总耗时分别为：修改前 **354.522 / 367.391 / 346.185 ms**，修改后 **64.485 / 67.535 / 63.901 ms**。修改后第一轮更慢，表中因此同时保留全部样本而不只报告最优值。

修改前日志显示，20,000 条修复产生的 tombstone 触发 COW 压缩，同时进行的启动 Phase 2 又回放 20,000 次变更。修改后先完成核对和持久化；压缩已经建好索引时无需再启动 Phase 2，重复汉字转换也由缓存消除。

全部六次运行都打印 `checks_passed=1`，每次两轮启动都保留 21,000 条记录和 20,000 个元数据正确的文件，`hyjy` 返回 6,667 条“会议纪要”；无变化重启的 `index.v6` 字节数、哈希、纳秒级修改时间完全一致，WAL 始终只有 8 字节文件头。原始输出保存在 `build/optimization/local-startup-{before,after}-{1,2,3}.txt`，机器可读汇总保存在 `build/optimization/local-startup-results.json`。
