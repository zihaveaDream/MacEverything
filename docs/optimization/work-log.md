# 优化工作日志

时间使用 Asia/Shanghai（UTC+08:00）；区分计划、代码确认和实际运行结果。

## 2026-09-05 — 基线与文档

- 用 orb -m ubuntu 检查环境/Git，确认 Ubuntu 25.10 aarch64，直接访问共享工作区。
- 当前分支 win-everything，仅 origin remote；已有未提交多磁盘持久化改动全部保留。
- 阅读已有项目文档、多磁盘说明、Makefile、测试脚本、搜索状态模型与列表交互。
- 先建立项目方案、日志和验收文档，再修改业务代码。
- 源码确认分页游标、查询取消、构建依赖、搜索状态与交互差异；详细编号见项目方案。
- 初始 Linux 环境无 Swift/Xcode；原生构建与 UI 验证待执行，所有环境操作继续在 Ubuntu。
- 留存 `build/optimization/baseline.patch`、`baseline-status.txt`，用于区分原有多磁盘工作与本轮优化。这是修改基线备份，不是本轮完整提交。

## 2026-09-05 — 检查方法与环境准备

1. 沿 App → Bridge → Core → 持久化/HTTP → 测试入口检查，先登记 O01–O08，再随代码和测试证据扩展到 O21。问题、优先级与处理结果见[项目检查与优化](2026-09-05-project-review.md)。
2. 确认 macOS 应用依赖 AppKit、FSEvents、磁盘 UUID 等平台服务。没有把这些接口改写成 Linux 模拟实现，也没有在 Ubuntu 启动 macOS 二进制。
3. 在 Ubuntu 依据 [Swift Linux 官方指南](https://www.swift.org/install/linux/) 使用 Swiftly 安装 Swift 6.2.3，工具链实际位于 `/home/r3d/.local/share/swiftly/toolchains/6.2.3`。Swiftly 安装提示缺少部分可选依赖并返回非零；随后直接核验工具链、编译和运行测试成功。没有修改用户 shell 启动文件。
4. 在 Ubuntu 安装 `libre2-dev`，用 Linux Swift 自带的真实 CoreFoundation/libdispatch 和系统 RE2 编译现有 C++ 搜索实现。仅对 `F_NOCACHE`、dispatch 队列优先级、RSS 读取增加平台条件。
5. 全部命令均经 `orb -m ubuntu`。编辑使用补丁；较大的编辑脚本先放入被忽略的 `build/optimization/`，再在 Ubuntu 执行。两次过长的内联脚本命令未正常结束，已中断并改用脚本文件，未把中断过程记为成功验证。

## 2026-09-05 — 查询正确性与稳定性

- **数值边界**：新增 `QueryNumber.h`，替换 `stod`/`stoi` 异常路径；校验空值、小数、单位、uint64 边界与范围顺序。非法过滤条件产生不可能匹配的范围。
- **日期边界**：校验真实年月日、闰年与相对数量；按每个日历边界重新计算夏令时。匹配时保留有符号时间，避免 1970 年之前的日期被当作超大正数。
- **复杂度限制**：解析输入最多 64 KiB，分组最多 128 层，防止异常输入导致深递归。
- **语法组合**：支持带空格的引号参数、转义、分组中的范围比较、大小写与正则/整词组合；处理粘贴产生的各种 ASCII 空白。
- **真实基线复现**：从当前 HEAD 单独取出本轮修改前未发生变动的解析器文件，在隔离目录编译，捕获 `size:.`、`dm:abcd-ef-gh`、超大相对日期的异常。结果为 **3/3 触发原有异常**，分别为 `stod`、`stoi`、`stoi`。原始输出在 `build/optimization/baseline-reproduction.log`。
- **结果验证驱动修复**：扩大引擎回归后曾出现 7 项失败，其中 6 项确认是区分大小写的正则、通配符、整词/完整文件名错误使用小写缓存。改为按模式使用原始字符串；整词匹配同时去掉每条记录的字符串拷贝。另一项是测试把重建接口成功码误写为 200，按已有接口约定修正为 202，未改动接口契约。
- **最终组合复核**：发现把整个普通查询加引号会破坏 `ext:` 等结构化条件。改为 `case:<...>`、`ww:<...>`、`wfn:<...>` 分组处理所有匹配词，保留元数据过滤；补充多词、OR、大小写、整词、完整文件名和原始正则回归。搜索宏保护引号与正则，且仅展开一次。

## 2026-09-05 — 搜索状态、性能与交互

- 保存 `activeQueryTask`，输入变化立即取消任务和引擎会话；代次校验拦截过期结果。清空全文、切换数据库、关闭窗口也取消对应任务。
- 增加“搜索中”和“按回车搜索”状态。关闭边输入边搜索后，服务刷新、选项与范围变化不会擅自提交尚未确认的新文本；新搜索期间不可通过快捷键打开旧结果。
- 删除无用途的 Objective-C 结果数组缓存；分页用 `ResultPageCursor` 管理可见前缀，在 MainActor 同步取下一页。删除结果后重新对齐并补位，避免遗漏下一条或删完整页后无法显示剩余结果。
- 全文列表增加方向键、回车、复制路径、删除、Quick Look、嵌入预览和选中行滚动；结果内查找同时支持文件名和片段。
- 统一打开、废纸篓、Terminal 的失败反馈；批量删除保留已成功项并一次汇总失败。保留原有离线卷身份验证。
- “达到上限”不再被表述成“超过上限”；全文使用 `min(设置上限, 200)` 并给出提示。
- 常规文件图标按类型缓存；应用包仍保留专有图标。空文件显示零大小；补齐图标按钮辅助功能标签和 34 组中英文文案。

## 2026-09-05 — 历史、设置、全文与 HTTP

- `SearchHistoryStore` 使用可注入设置和 UserDefaults。读写前检查持久化修订，多窗口合并最新记录；清空通知取消待写入任务并清除建议。覆盖禁用、零/负上限、损坏 JSON、过长输入与计数溢出。
- 索引路径拒绝空白和相对路径，防止意外转成当前工作目录；范围判定尊重路径组件边界和 `/` 根目录。
- 全文索引提供候选 ID；共享 `ContentSearch` 先筛选范围，再分批读取真实文件生成片段，最后应用数量上限，避免无效候选耗尽结果额度。GUI 与 HTTP 都使用该实现，每批 32 个文件并检查会话取消。
- Blocks 不能直接捕获 C++ 结构化绑定的首次编译错误已修正为普通局部变量；随后实际全文临时文件和 HTTP 检查通过。
- HTTP 增量组装请求，覆盖 TCP 任意分片；限制请求头/正文大小，校验 Content-Length，收齐正文后才执行路由。接收总期限 5 秒，发送配置超时并处理 SIGPIPE/EINTR。
- 回收已结束连接线程，最多保留 32 个活动连接；停止服务时先唤醒并等待监听线程，再关闭描述符，避免描述符重用竞态。
- 引擎和数据库查询会话表使用弱引用；活动任务持有计数器，过期会话分批清理，避免窗口/请求 ID 无限积累强引用。

## 2026-09-05 — 工程与验证入口

- Makefile 纳入 Core 的 Objective-C++ 源码、Foundation、Blocks/ARC 与核心/测试头文件依赖，避免遗漏既有多磁盘实现。Linux `make test-fast` 路由到可移植检查；原生入口仍保留。
- 新增生产代码测试入口：`run-portable-tests.sh`、`run-swift-tests.sh`、`run-search-tests-linux.sh`。Swift 检查实际输入/历史/游标逻辑；C++ 检查实际解析器、搜索引擎、内容读取和回环 HTTP。
- 新增 `check-project-resources.py`，核对双语键、格式占位符、重复标识符、Xcode Swift 文件注册和 plist。两份新增 Swift 文件已注册到工程。
- 在 Ubuntu 读取共享的 macOS 26.2 SDK 与匹配的 Darwin Swift 模块，使用 **Linux 编译器** 对全部 App Swift 做 macOS 目标类型检查，对 Core/Bridge/原生测试入口做 C++/Objective-C++ 语法检查。脚本为 `check-macos-sources-linux.sh`，不执行链接、签名、GUI 或 macOS 程序。
- 修正中英文 README 的扩展名列表、大小范围示例；旧 `project-guide` 加历史说明；新增[当前项目文档](../architecture-current.md)与可重复[验证记录](validation.md)。

## 2026-09-05 — 交付边界

- 最后一轮回归全部通过：Core 370 项、Swift 输入/历史/分页 38 项、刷新节流 44 项、ASan/UBSan 扩展引擎 217 项；macOS 目标源码检查通过，既有 Swift 6 迁移警告保留在记录中。
- 对比初始差异，原有 26 个已跟踪修改路径仍在，15 个未参与本轮编辑的文件差异逐字节一致。重叠文件按组合修改复核；比对结果为 `build/optimization/preserved-changes.log`，不能将此检查理解为所有原有改动在重叠文件中完全不变。
- 实际结果、准确命令、检查数和残留编译警告统一记录在[验证与验收](validation.md)；不使用历史性能数据证明本次优化幅度。
- 所有 Git 只读检查都在 Ubuntu 执行；未提交、未推送、未修改 remote，未覆盖原有多磁盘工作。当前仅有 `origin`，后续推送必须遵守项目要求使用正确的 `fork`。
- 按用户要求保持 Ubuntu 操作，未运行 `xcodebuild`、原生 UI/FSEvents/挂载卷测试，也未生成 DMG。原生发布验收和真实数据性能测量保留明确待办。
- 构建日志和基线副本位于被忽略的 `build/optimization/`；执行 `make clean` 会删除这些本地证据，需长期保留时先归档。

## 2026-09-05 23:11 — 用户追加生成 DMG

- 用户追加要求生成新的 DMG。继续以 Orb Ubuntu 为命令入口，通过 OrbStack `mac` 调用宿主原生工具；Git、日志读取和产物归档仍在 Ubuntu。此阶段开始执行原生构建，不再沿用首轮“仅 Linux 运行检查”的验证范围。
- 宿主工具为 Xcode 26.5（17F42）、macOS 26.5 SDK，目标 arm64 / macOS 14.0。使用现有 `scripts/build-release-dmgs.sh arm64`，其内部调用 `xcodebuild` 与 `scripts/create-dmg.sh`；不下载旧发布包替代当前源码。
- 使用独立 DMG 暂存目录，保留 `artifacts/` 中旧安装包；源码版本维持 1.5.45（build 8）。本轮不修改业务代码、版本号或 Git remote。
- `mac /usr/bin/xcodebuild` 首次调用受 OrbStack 路径转换影响返回 `posix_spawn` 找不到文件；查阅本地 `macctl run --help` 后改为 `mac xcodebuild`，工具识别成功，未修改系统路径。
- Release 原生构建成功；`scripts/run-core-tests.sh --fast` 实际 **1651 passed / 0 failed**，包含新增解析/全文/HTTP 检查以及既有持久化、迁移、多卷和真实 FSEvents 临时文件回归。
- `hdiutil verify` 通过；只读挂载后核验包内应用、`/Applications` 快捷方式和主程序一致性；应用与镜像内副本均通过 `codesign --verify --deep --strict`，验证挂载已卸载。
- 23:13:15 归档 `artifacts/MacEverything-1.5.45-optimized-arm64-20260905-231315.dmg`（3,742,281 bytes），同时生成 `.dmg.sha256` 与 JSON 产物信息。SHA-256：`c4f67d37c775b5939fed75c39a9a49573fc064dbd32105c7eba6e6df894c132b`。
- 原始日志：`build/optimization/native-build.log`、`native-core-tests.log`、`native-dmg-verification.log`。现阶段已完成可安装产物；未启动应用替用户完成视觉验收，未对实体外接盘执行拔插测试，未提交或推送 Git。
