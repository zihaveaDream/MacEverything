# 验证与验收

## 环境和范围

验证日期：2026-09-05，首轮结果核对时间 12:24，追加原生打包完成于 23:13（Asia/Shanghai）。命令入口与 Git 操作均通过 Orb Ubuntu。首轮为 Linux 运行测试及 macOS 目标源码检查；用户追加生成 DMG 后，通过 OrbStack `mac` 调用宿主工具，完成原生链接、快速回归和打包。

| 项目 | 实际环境 |
| --- | --- |
| 系统 | Orb Ubuntu 25.10，aarch64，Linux 7.0.14-orbstack |
| 工作区 | `/Users/r3d/Documents/myProject/MacEverything`，共享目录 |
| C++ | Ubuntu clang 20.1.8，C++20 |
| Swift | Linux Swift 6.2.3，`/home/r3d/.local/share/swiftly/toolchains/6.2.3` |
| 搜索依赖 | Linux Swift CoreFoundation/libdispatch；`libre2-dev:arm64 20250805-1` |
| 只读 macOS 输入 | `/mnt/mac/Library/Developer/CommandLineTools/SDKs/MacOSX26.2.sdk` 与 `/mnt/mac/Library/Developer/CommandLineTools/usr/lib/swift` |
| macOS 检查目标 | arm64，macOS 14.0，Swift 5 语言模式，与当前工程一致 |
| 追加原生构建 | 宿主 Xcode 26.5（17F42），macOS 26.5 SDK，arm64 Release；经 Ubuntu `mac` 发起 |

## 实际结果

| 检查 | 结果 | 覆盖及证据 |
| --- | --- | --- |
| 修改前解析器复现 | 3/3 非法输入触发原异常 | `baseline-reproduction.log`；不是修复后测试失败 |
| 可移植 Core | **370 passed / 0 failed** | 现有 tokenizer/parser/节流规则，新增数值、日期、DST、分组、引号、HTTP 分片边界；`fast-tests.log` |
| Swift 输入/历史/分页 | **38 checks passed** | 宏/正则/选项组合、路径组件、多窗口与清空、损坏历史、分页删除与补位；`fast-tests.log` |
| Swift 刷新节流 | **44 passed / 0 failed** | 现有焦点、冷却、事件合并和回调检查；`fast-tests.log` |
| 扩展搜索引擎 + ASan/UBSan | **217 passed / 0 failed** | 实际搜索引擎、RE2、会话取消/释放、全文真实文件、HTTP 生命周期；`search-sanitizers.log`；未出现 sanitizer 错误 |
| macOS 目标源码 | **通过，含既有警告** | 全部 26 个 App Swift 文件类型检查；Core C++/Objective-C++、Bridge 和 `test_all.cpp` 语法检查；`macos-sources.log` |
| 工程资源 | **通过** | 366 个源码本地化键均在中英文存在且格式参数一致；26 个 Swift 文件注册；无重复工程标识符；plist 可解析 |
| 脚本与差异 | **通过** | 5 个相关脚本 `bash -n`，`git diff --check` |
| 追加原生构建 | **BUILD SUCCEEDED** | `scripts/build-release-dmgs.sh arm64`，包含 App、MCP 与依赖打包；`native-build.log` |
| 追加原生 Core 快速回归 | **1651 passed / 0 failed** | `scripts/run-core-tests.sh --fast`；包含真实 FSEvents 临时文件、持久化/迁移/多卷身份和新增搜索回归；`native-core-tests.log` |
| 追加 DMG/签名 | **通过** | `hdiutil verify`、只读挂载、镜像内 App `codesign --verify --deep --strict`、主程序一致性及 Applications 链接；`native-dmg-verification.log` |

这些数字是各套件的断言/检查次数，包含参数化循环，不能理解成相同数量的独立功能场景；Linux 和原生套件有交集。HTTP 检查包含 200 次连续健康请求；它证明基本生命周期回归通过，不代表高并发压力测试或生产级吞吐测量。未执行 TSan、完整慢速集成套件、实体磁盘拔插和百万文件基准。

## 可重复执行命令

以下命令均在宿主侧通过 `orb -m ubuntu` 进入 Ubuntu；命令内的编译器也是 Linux 程序。日志输出目录属于被忽略的本地构建目录。

```sh
orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && mkdir -p build/optimization && SWIFT_TOOLCHAIN_ROOT=/home/r3d/.local/share/swiftly/toolchains/6.2.3 SWIFTC=/home/r3d/.local/share/swiftly/toolchains/6.2.3/usr/bin/swiftc make test-fast > build/optimization/fast-tests.log 2>&1'

orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && SWIFT_TOOLCHAIN_ROOT=/home/r3d/.local/share/swiftly/toolchains/6.2.3 SANITIZE=1 bash scripts/run-search-tests-linux.sh > build/optimization/search-sanitizers.log 2>&1'

orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && SWIFTC=/home/r3d/.local/share/swiftly/toolchains/6.2.3/usr/bin/swiftc MACOS_SDK=/mnt/mac/Library/Developer/CommandLineTools/SDKs/MacOSX26.2.sdk MACOS_SWIFT_LIB=/mnt/mac/Library/Developer/CommandLineTools/usr/lib/swift bash scripts/check-macos-sources-linux.sh > build/optimization/macos-sources.log 2>&1'

orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && python3 scripts/check-project-resources.py && bash -n scripts/run-portable-tests.sh scripts/run-search-tests-linux.sh scripts/run-swift-tests.sh scripts/run-core-tests.sh scripts/check-macos-sources-linux.sh && git diff --check'
```

Linux 测试二进制位于 `build/tests/portable/`。更换环境时应调整工具链路径，不能假定任意 Swift 编译器都能加载这组 macOS SDK 模块。上述首轮命令没有调用 `xcodebuild`。

追加原生打包的实际命令：

```sh
orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && mkdir -p build/optimization/dmg-staging && ARTIFACT_DIR="$PWD/build/optimization/dmg-staging" ORBENV=ARTIFACT_DIR mac bash scripts/build-release-dmgs.sh arm64 > build/optimization/native-build.log 2>&1'

orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && mac bash scripts/run-core-tests.sh --fast > build/optimization/native-core-tests.log 2>&1'
```

镜像归档为 `artifacts/MacEverything-1.5.45-optimized-arm64-20260905-231315.dmg`，版本 1.5.45（build 8），大小 3,742,281 bytes。归档副本与已验证镜像的 SHA-256 一致：`c4f67d37c775b5939fed75c39a9a49573fc064dbd32105c7eba6e6df894c132b`。旁边保存 `.dmg.sha256` 和 JSON 构建信息，旧安装包保留。

## 关键回归证据

- **非法输入**：`size:.`、无效日期和超长相对数量不再抛出转换异常；非法范围匹配不到文件。uint64 最大整数仍精确，溢出值被拒绝。
- **日期语义**：2024-02-29 合法、2023-02-29 非法；America/New_York 的春季切换日为 23 小时、秋季为 25 小时；纪元之前的文件日期仍能正确匹配。
- **组合查询**：分别打开/关闭 trigram 验证 case/regex/glob/ww/wfn；多词选项和 OR 保留扩展名过滤；引号内的空格、正则运算符不成为外层语法。
- **全文结果**：临时建立“范围外真命中”“范围内假 trigram 候选”“范围内真命中”，设置上限 1 仍返回最后的有效文件和真实片段；HTTP 不返回假候选。临时目录测试后删除。
- **HTTP**：遍历每个 TCP 分割点及逐字节输入；截断正文不执行重建回调；非法 Content-Length 返回 400；完整重建请求保持 202。使用临时回环端口，测试不操作正在运行的个人索引服务。
- **UI 状态逻辑**：测试纯 Swift 的输入、宏、历史和分页；实际 SwiftUI/MainActor 交互仅完成类型检查，尚未进行视觉和运行时确认。

## 保留的警告与限制

1. Linux Swift 测试链接器提示一个测试二进制包含 RWX LOAD 段。测试编译/执行均成功；该提示来自 Linux 验证产物，不能推断 macOS 应用具有同样的二进制布局。
2. macOS 目标 Swift 检查提示既有 Quick Look 协议的 actor 隔离与 `SearchServiceModel` 捕获非 Sendable 桥接对象问题。当前 Swift 5 模式允许编译；切换 Swift 6 前需要结合真实回调线程修复。没有通过关闭警告或未经证明的 `@unchecked Sendable` 掩盖问题。
3. 追加原生构建、Ad Hoc 签名和 DMG 已完成，未做公证。快速套件已覆盖真实 FSEvents 临时文件事件；权限弹窗、Quick Look 视觉交互和实体卷拔插仍需手工确认。
4. 查询取消减少无用计算、去除重复缓存与整词拷贝、限制 HTTP 线程等为代码层优化；没有可靠数据证明真实索引的延迟或 RSS 改善百分比。

## 剩余手工与扩展验收

原生 Release、快速回归和打包已完成。下列为仍待执行的完整集成或用户场景验收：

| 场景 | 操作 | 预期 |
| --- | --- | --- |
| 扩展集成 | 完整慢速集成与压力套件 | 真实环境下增量和并发行为符合预期 |
| 文件增量 | 新建、删除、重命名后重启，触发 WAL 恢复 | 无漏记录、重复记录或旧文件复活 |
| 外接磁盘 | 拔出、同名异盘、重挂载、扫描权限失败后重试 | 不串库，不操作错误磁盘，不因失败清空旧索引 |
| 异步搜索 | 连续快速输入、清空、切换文件名/全文、切换数据库 | 不显示过期结果，不打开旧选中项 |
| 手动提交 | 关闭边输入边搜索，输入后切换筛选/等待服务刷新 | 保持“按回车搜索”，提交后才执行当前输入 |
| 分页/筛选 | 101 条以上结果，删除页内项与整页，再继续加载；全文结果内查找 | 不漏项、不越界；删除可见页后仍显示后续结果 |
| 多窗口历史 | 两窗口输入，设置中清空，等待原 2 秒记录窗口 | 历史与建议不被旧缓存恢复 |
| 键盘/预览 | 文件名及全文列表方向键、回车、复制、删除、空格、Escape | 选中项正确，Quick Look 随选择更新，Escape 优先关闭预览 |
| 文件失败 | 文件移动/失效/不可写，多选部分失败，Terminal 启动失败 | 给出具体原因，成功项保留，批量失败只汇总一次 |
| 视觉/辅助功能 | 最小窗口、浅/深色、中英文、缩放、VoiceOver | 无遮挡/截断，按钮标签和焦点顺序合理 |
| 性能 | 使用实际数据库测冷启动、峰值 RSS、查询 P50/P95、卷重连 | 留存环境、样本和前后结果，不以小型回归冒充基准 |
| 安装体验 | 打开新 DMG，拖入 Applications，再启动应用 | 安装和首次启动符合预期 |

以上场景在真正执行之前保持“待执行”；新安装包现已可供用户手工测试。
