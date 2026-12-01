# 按磁盘保留索引与增量同步

## 用户可见变化

- 搜索页面新增数据库选择，默认“所有数据库”，也可单独选择本机或某块外接盘；每个窗口独立选择。
- 每个挂载卷使用稳定的磁盘 UUID 标识，并保存为独立的索引数据库。退出软件、弹出硬盘和重新启动均保留离线记录。
- 离线文件显示所属硬盘。离线时可查文件名、路径、大小及已保存的修改时间；打开、预览、重命名、删除等操作会核对当前实际挂载的磁盘身份。
- 同名但不同 UUID 的硬盘彼此隔离。同一块盘改名或挂载路径变化后，更新记录中的路径以及相关扫描范围。
- 默认自动发现 `/Volumes` 下的外接卷；指定某个外接盘子目录后，仅扫描指定目录。具体磁盘/目录的排除规则仍然有效。旧版默认的整项 `/Volumes` 排除不再阻止独立磁盘索引。
- 内容全文搜索仍使用本机内容索引；选择外接盘进行 `infile:` 搜索时，界面会说明适用范围。

## 数据保存与迁移

文件索引从可清理的 `~/Library/Caches/com.maceverything.app` 移到：

```text
~/Library/Application Support/com.maceverything.app/
  local/                 本机 index.v6、index.wal 与内容索引
  volumes/catalog.plist  磁盘身份、路径、事件进度、待重试目录
  volumes/<磁盘ID>/      每卷独立 index.v6、index.wal
  legacy-backup/         升级前聚合索引的持久备份
```

迁移先复制旧库，再导入，包括只有 WAL 的可恢复记录；原缓存保留。旧格式缺乏磁盘 UUID，外接盘旧记录作为“历史索引”离线库保存，不按盘名猜测归属。当前挂载盘使用自己的 UUID 建立索引，防止另一块同名盘导致历史记录被删除。迁移标记只有在数据持久化验证后才保存。

## 增量同步与性能

- 缓存加载后即可查询，在后台同步。外盘使用每设备 FSEvents 日志和日志 UUID，避免跨机器使用外接盘时混用主机事件序号。依据：[Apple FSEvents 使用指南](https://developer.apple.com/library/archive/documentation/Darwin/Conceptual/FSEvents_ProgGuide/UsingtheFSEventsFramework/UsingtheFSEventsFramework.html)。
- 可用日志仅处理变化文件或受影响子目录；事件丢失、日志重置或无事件日志的文件系统需要重新枚举相应范围并比较元数据。这种核对保留旧库，只提交实际的增删改。
- 未变化文件不追加 WAL，不产生 tombstone；访问文件引起的 atime 变化不视作索引变化。修复 `getattrlistbulk` 中修改时间与访问时间读取顺序颠倒，避免无变化重连被误判为更新。
- 扫描前记录事件进度；回放与实时监听交接继续接收该进度后的事件，覆盖扫描期间和交接期间的变更。
- 无文件变化时仅更新小型事件 checkpoint，不重写主索引。索引压缩保留配置签名，修复下次启动将有效库误判过期的问题。
- 外盘扫描串行执行，每卷最多 4 个扫描线程；首次扫描批量构造索引，避免逐文件创建大量 WAL。后续变更使用 WAL，达到阈值才压缩。
- 读取失败、权限不足、磁盘断开或嵌套挂载遮挡时保留旧记录，并持久化待重试目录；下次重试受影响范围。
- 数据库选择在查询前生效；全库结果采用统一条数上限并让各库参与，最近文件按所有库的修改时间合并。快速输入会同时取消聚合任务与各库查询。

## HTTP API

- `GET /api/databases`：数据库列表、在线状态、同步状态及记录数。
- `GET /api/search?q=report&database=<id>`：限定数据库；省略 `database` 或传空值时检索全部。
- `GET /api/recent?database=<id>`：同样支持选择数据库。
- 文件结果新增 `databaseID`、`databaseName`、`online`；`/api/status` 汇总全部数据库。

## 验证

```sh
scripts/run-core-tests.sh --fast
build/tests/test_all --part 79 --part 80 --part 81 --part 82 --part 83 --part 84
```

其中真实 FSEvents 和临时 HTTP 测试需要普通 macOS 进程权限；限制文件事件或禁止绑定回环端口的沙箱无法完整运行这些集成测试。

覆盖写入失败后的双段 WAL 恢复、扫描时间戳与 `stat` 对照、事件增量、离线重启、同名磁盘隔离、改名、目录删除、旧库迁移、迁移重试、配置签名、无变化快照不重写、权限失败保护和多库查询/取消。安装包由本地 `xcodebuild` 和 `scripts/create-dmg.sh` 生成，保存到 `artifacts/`。
