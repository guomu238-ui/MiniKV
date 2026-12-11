# MiniKV — 基于 LSM-Tree 的轻量级 C++20 持久化键值存储引擎

MiniKV 是从跳表、预写日志到磁盘层级合并均独立实现的嵌入式键值存储，支持 Windows 和 Linux。核心库与命令行程序只依赖 C++20 标准库和必要的系统接口；测试使用 GoogleTest。

## 核心架构

```mermaid
flowchart TD
    subgraph Write["写入与持久化"]
        Put["Put / Delete"] --> WAL["WAL 追加与按配置刷盘"]
        WAL --> Mem["Active MemTable"]
        Mem -->|"达到阈值或手动 Flush"| Imm["Immutable MemTable"]
        Imm --> Flush["轮转 WAL，按键顺序写 SSTable"]
        Flush --> L0["L0 SSTable · 新到旧"]
        L0 --> Merge["Compaction · 最小堆多路归并"]
        Merge --> L1["L1 SSTable · 键区间互不重叠"]
        Flush --> Manifest["刷盘后原子替换 Manifest"]
        Merge --> Manifest
    end

    subgraph Read["点查询"]
        Get["Get"] --> RMem["Active MemTable"]
        RMem -->|"未命中"| RImm["Immutable MemTable"]
        RImm -->|"未命中"| RL0["L0 · 从新到旧查候选表"]
        RL0 -->|"L0 全部未命中"| RL1["L1 · 二分定位候选表"]
        RL0 --> Bloom["候选表 Bloom Filter"]
        RL1 --> Bloom
        Bloom -->|"可能存在"| Index["稀疏索引二分定位"]
        Index --> Block["读取一个数据块并校验 CRC32"]
    end

    subgraph Metrics["基准与看板"]
        Bench["minikv_bench"] --> Data["report.json · history.json · bundle.js"]
        Data --> Board["静态性能看板 · HTTP / 离线"]
    end
```

读取命中新版本立即返回。若命中墓碑，则停止向旧层查找并返回未找到。范围扫描对有序来源多路归并，只输出最新且存活的键。

## 核心工程特性

- **内存表**：手写 C++20 模板跳表 `SkipList`，支持有序查找、范围扫描与迭代；`MemTable` 用墓碑遮蔽旧版本。
- **崩溃恢复**：WAL 在修改内存表前顺序追加记录，使用 IEEE 802.3 CRC32 和系统原生刷盘。重启时回放有效记录、截断半写尾部。
- **磁盘查找**：不可变 SSTable 含带 CRC32 的数据块、内存稀疏索引和带魔数的 40 字节 Footer。Bloom Filter 使用跨平台确定性双哈希，默认 10 bits/key，在下述查空实验中减少了 99% 以上的数据块读取。
- **压缩与版本切换**：后台 Compaction 用最小堆多路归并，保留最新版本；覆盖全部旧数据时可丢弃墓碑。新表刷盘后原子替换带 CRC32 的 Manifest，旧表等读者释放句柄后再删除。
- **并发读取**：`shared_mutex` 保护内存状态，读取以不可变版本快照访问 SSTable。磁盘阶段不持有 DB 状态锁，同一文件句柄的定位与读取由 Reader 自身保护。
- **性能看板**：纯静态交互界面，无 CDN 依赖，可通过 HTTP、GitHub Pages 或本地双击查看同一套实测报告。

## 真实基准

以下数据来自 Windows x86_64、GCC 16.2.0、Release 环境下的一次完整 `minikv_bench` 运行。吞吐基准仍写 WAL，关闭逐笔同步刷盘；崩溃实验则开启逐笔同步刷盘。

| 工作负载 | 操作数 | 吞吐 (ops/s) | 平均延迟 (μs) | P99 (μs) |
| --- | ---: | ---: | ---: | ---: |
| 顺序写入 | 50,000 | 232,402 | 4.30 | 20.8 |
| 随机写入 | 50,000 | 183,540 | 5.45 | 22.8 |
| 随机命中点查 | 50,000 | 48,138 | 20.77 | 66.2 |
| 范围扫描，每次 100 键 | 2,000 | 9,177 | 108.96 | 343.8 |

- **Bloom Filter**：对键区间内同一批 30,000 个缺失键，数据块读取从 **180,000 降至 1,411**，减少 **99.22%**。该查空负载的吞吐提升 **86.7×**，误判率为 **0.784%**。
- **Compaction**：40,000 次写入及 5,000 次删除后，SSTable 从 **51 个降至 1 个**，占用从 **6,126,285 字节降至 1,504,054 字节**（约 6.13 MB → 1.50 MB），回收 **75.45%**。
- **崩溃恢复**：强制终止仍在写入的子进程，再向 WAL 追加 9 字节半写残尾。重启后 **5,000 / 5,000** 个已提交键逐条匹配，残尾已截断。

## 快速开始

### 构建与测试

需要 CMake 3.20+、Ninja 和支持 C++20 的编译器。Linux 使用 GCC；Windows 可使用 MinGW-w64，或在已加载 MSVC 环境的开发者终端运行。若 Windows 构建路径含中文，请使用支持 UTF-8 路径的 Ninja。

在项目根目录运行以下命令，适用于 Bash 和 PowerShell：

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

CTest 注册 44 项用例，覆盖基础数据结构、WAL 与 SSTable、并发读写及压缩、真实进程强杀恢复、CLI 和基准产物。只构建核心库和命令行程序时，配置阶段可加 `-DMINIKV_BUILD_TESTS=OFF`。

在提供相应 sanitizer 运行时的 Linux GCC 或 Clang 环境中，分别使用独立构建目录：

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMINIKV_ENABLE_ASAN_UBSAN=ON
cmake --build build-asan
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMINIKV_ENABLE_TSAN=ON
cmake --build build-tsan
TSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir build-tsan -R "EightThreads|Compaction|StorageTest" --output-on-failure
```

### 体验 CLI

Linux 运行 `./build/minikv_cli --db ./minikv_data`；Windows 运行 `.\build\minikv_cli.exe --db .\minikv_data`。CLI 默认逐笔同步 WAL，也支持通过标准输入传入命令脚本。

```text
put apple "green fruit"
put banana yellow
get apple
scan apple banana 10
del banana
flush
compact
stats
quit
```

### 运行基准与打开看板

```bash
./build/minikv_bench --output-dir dashboard/data
```

```powershell
.\build\minikv_bench.exe --output-dir dashboard/data
```

基准写出 `report.json`、`history.json` 和 `bundle.js`。同一输出目录下，历史文件保留最近 30 次记录。可以直接双击 `dashboard/index.html` 使用离线包，也可以在项目根目录启动本地 HTTP 服务后访问 `http://127.0.0.1:8000/`：

```sh
python -m http.server 8000 --bind 127.0.0.1 -d dashboard
```

发布在线看板时，在仓库的 **Settings → Pages → Build and deployment** 中将 **Source** 设为 **GitHub Actions**。推送到 `main`、`master` 或手动触发工作流，通过测试和基准门禁后，发布作业会显示站点地址。拉取请求执行检查并上传基准报告。

## 项目结构

```text
MiniKV/
├── .github/workflows/ci.yml
├── .gitignore
├── CMakeLists.txt
├── README.md
├── include/minikv/
│   ├── bloom_filter.hpp
│   ├── compaction.hpp
│   ├── crc32.hpp
│   ├── db.hpp
│   ├── options.hpp
│   ├── skiplist.hpp
│   ├── sstable.hpp
│   ├── status.hpp
│   └── wal.hpp
├── src/
│   ├── bench_main.cpp
│   ├── bloom_filter.cpp
│   ├── cli_main.cpp
│   ├── compaction.cpp
│   ├── crc32.cpp
│   ├── db.cpp
│   ├── sstable.cpp
│   └── wal.cpp
├── tests/
│   ├── crash_worker_main.cpp
│   ├── test_cli_bench.cpp
│   ├── test_compaction_concurrency.cpp
│   ├── test_crash_recovery.cpp
│   ├── test_skiplist_bloom.cpp
│   └── test_wal_sstable.cpp
└── dashboard/
    ├── .nojekyll
    ├── app.js
    ├── index.html
    └── styles.css
```
