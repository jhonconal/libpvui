# libpvui

`libpvui` 是一套参考 [`pv` (Pipe Viewer)](https://www.ivarch.com/programs/pv.shtml) 核心统计与监控思想、采用**洁净室（Clean-Room）**方式独立开发的通用 C99 / C++17 进度追踪与第三方 UI 接入 SDK，并附带独立命令行工具 `pvui-cli` 与双向 Unix Socket 控制协议。

> 详细架构设计与协议细节请参阅：[libpvui_sdk_design](docs/libpvui_sdk_design.md)

---

## 目录

- [项目简介](#项目简介)
- [软件框架](#软件框架)
- [编译构建](#编译构建)
- [CLI 工具（`pvui-cli`）指令说明](#cli-工具pvui-cli指令说明)
- [NDJSON 事件与 Socket 双向控制指令协议](#ndjson-事件与-socket-双向控制指令协议)
- [使用与第三方 UI 接入](#使用与第三方-ui-接入)
- [完整 C / C++ API 操作清单](#完整-c--c-api-操作清单)
- [LICENSE](#license)

---

## 项目简介

`pv` 在速率平滑、管道背压补偿、外部进程描述符监控方面设计成熟，但作为终端 CLI 工具，存在全局状态、POSIX 信号接管（`SIGALRM`/`SIGTTOU`）、终端依赖及 GPLv3+ 传染性等限制，难以直接嵌入桌面或跨平台图形界面程序。

`libpvui` 将其核心工程能力重新抽象为**无全局状态、无信号侵入、跨语言友好的嵌入式基础库**：

* **C99 稳定 ABI + C++17 Header-Only RAII**：核心以带 `struct_size` / `PVU_ABI_VERSION` 的 C99 接口导出（`pvui::pvui`），天然支持 C/C++ 及 Python/Rust/Go/C# FFI；同时提供零额外编译依赖的 `pvu.hpp`（`pvui::pvui_cpp`）。
* **实例完全隔离**：无任何静态可变全局变量，不注册信号处理器，不操作 `termios`，单进程内可安全并发运行多个独立进度会话（`pvu_session_t`）。
* **Push + Pull 双模消费**：
  * **Push 模式**：按 `emit_interval_ms` 节流触发 `pvu_event_cb` 回调，且严格**释放内部锁后再调用用户回调**，回调内可直接反向控制不会死锁；
  * **Pull 模式**：支持每帧随时拉取单块连续内存的聚合/子项快照（`pvu_session_take_snapshot`），或零堆分配读取单子项（`pvu_item_read_snapshot`）。
* **专业统计与精确计时**：
  * 防抖瞬时速率 + 环形缓冲滑动窗口平均速率（`avg_rate`）+ **Welford 在线均值/标准差**（无高速率平方溢出）；
  * 单调时钟（`CLOCK_MONOTONIC`）驱动，自动扣除人工暂停时长；
  * 显式 `size_known` 语义区分确定态与不确定态（未知总量时固定 `percentage = -1.0`、`eta_valid = false`）。
* **开箱即用的适配器、跨进程双工 Sink 与 CLI 工具**：
  * **流传输适配器（`pvu_transfer_run`）**：支持 FD 与自定义读写回调、`copy_file_range` 零拷贝及自动回退、管道 `FIONREAD` 未消费字节补偿、稀疏写、令牌桶动态限速，以及基于 `eventfd`/`pipe` + `poll()` 的无信号毫秒级取消；
  * **外部进程监控适配器（`pvu_watch_run`）**：Linux 下基于 `/proc/<pid>/fd` 与 `/proc/<pid>/fdinfo` 实时跟踪外部进程文件读写位置与关闭滞留展示；
  * **NDJSON 单向/双工 Sink**：支持 FD、单向 Unix Socket，以及支持接收 `pause`/`resume`/`cancel`/`set_rate_limit`/`snapshot` 控制指令的双向 Unix Socket；
  * **独立 CLI（`pvui-cli`）**：无需编码即可通过管道、独立进度 FD 或双向 Socket 对接任意前端界面。

---

## 软件框架

### 1. 分层架构

```mermaid
flowchart TD
    subgraph Producers["1. 数据源与适配器层 (Producers & Adapters)"]
        P1["业务自定义任务 (下载 / 编解码 / 批处理)"]
        P2["流传输适配器 (pvu_transfer_run)"]
        P3["进程 FD 监控适配器 (pvu_watch_run)"]
        P4["命令行封装 (pvui-cli)"]
    end

    subgraph Core["2. 核心计算引擎层 (Core Engine - src/core)"]
        C1["会话与多子项管理器 (session.c)"]
        C2["单调时钟与无信号唤醒 (clock.c / wakeup.c)"]
        C3["速率 / 滑动窗口 / Welford 统计 (calc.c)"]
        C4["纯函数格式化工具 (format.c)"]
    end

    subgraph Bridge["3. UI 桥接与输出层 (UI Bridge & Sinks)"]
        B1["Push 节流事件回调 (pvu_session_add_listener)"]
        B2["Pull 一致快照与零分配读取 (take_snapshot / read_snapshot)"]
        B3["NDJSON 单向/双工 Sink (ndjson_sink.c: FD / Unix Socket)"]
        B4["C++17 RAII 封装 (include/pvu/pvu.hpp)"]
    end

    subgraph UIs["4. 第三方 UI 消费层 (Third-Party UIs)"]
        U1["Qt / GTK (事件队列异步更新)"]
        U2["Dear ImGui / SDL (每帧 Pull 渲染)"]
        U3["Electron / Tauri / Python (NDJSON + JSON 控制指令)"]
    end

    P4 --> P2
    P4 --> P3
    P1 -->|"pvu_item_advance / set_current"| C1
    P2 -->|"字节计数与 FIONREAD 补偿"| C1
    P3 -->|"多 FD 位置扫描"| C1

    C1 --> C2
    C1 --> C3
    C1 --> C4

    C1 -->|"达到 emit_interval_ms 或状态跃迁"| B1
    C1 -->|"线程安全快照拷贝"| B2
    B1 --> B3
    B1 --> B4
    B2 --> B4

    B4 --> U1
    B2 --> U2
    B3 --> U3
    U1 -.->|"pause / resume / cancel / set_rate_limit"| C1
    U2 -.->|"pause / resume / cancel / set_rate_limit"| C1
    U3 -.->|"双工 Socket JSON 指令"| B3
    B3 -.->|"执行控制并回复 cmd_ack"| C1
```

### 2. 目录结构

```text
libpvui/
├── CMakeLists.txt                   # CMake 构建配置 (库、CLI、导出目标、测试与示例)
├── LICENSE                          # MIT License
├── README.md
├── cmake/
│   └── pvuiConfig.cmake.in          # find_package(pvui CONFIG) 模板
├── pkgconfig/
│   └── pvui.pc.in                   # pkg-config 模板
├── include/pvu/
│   ├── pvu.h                        # 核心 C99 公共接口头文件
│   └── pvu.hpp                      # C++17 Header-Only RAII 封装
├── src/
│   ├── core/                        # 核心引擎 (无系统强耦合，可独立裁剪编译)
│   │   ├── internal.h
│   │   ├── session.c                # Session/Item 生命周期、聚合快照、无锁清理、防死锁回调与限速
│   │   ├── calc.c                   # 防抖瞬时速率、环形窗口平均速率、Welford 方差与 ETA
│   │   ├── clock.c                  # CLOCK_MONOTONIC / CLOCK_REALTIME 时钟封装
│   │   ├── wakeup.c                 # Linux eventfd / POSIX pipe 无信号唤醒句柄
│   │   └── format.c                 # 线程安全字节/速率/ETA 格式化辅助函数
│   ├── adapters/                    # 可选内置适配器 (-DPVU_ENABLE_ADAPTERS)
│   │   ├── transfer.c               # 流传输适配器 (零拷贝 / FIONREAD / 稀疏写 / 无信号取消)
│   │   ├── watch_linux.c            # Linux /proc/<pid>/fdinfo 外部进程监控
│   │   └── watch_stub.c             # 非 Linux 平台占位实现 (返回 PVU_ERR_NOT_SUPPORTED)
│   └── sinks/                       # 可选输出 Sink (-DPVU_ENABLE_NDJSON)
│       └── ndjson_sink.c            # NDJSON 序列化、Unix Socket 输出与双工 JSON 控制指令解析
├── tools/
│   └── pvui_cli.c                   # 独立命令行工具 pvui-cli
├── examples/
│   ├── c_basic_progress.c           # C99 Push 回调与格式化示例
│   ├── cpp_ndjson_cli.cpp           # C++17 RAII + NDJSON Sink 示例
│   └── qt_ops_demo/                 # Qt5/Qt6 GUI 综合演示 (cp / mv / tar / md5sum)
│       ├── CMakeLists.txt
│       ├── main.cpp
│       ├── main_window.hpp / .cpp   # 主界面：Push/Pull 双模、动态限速、暂停扣除、多子项表
│       ├── task_runner.hpp / .cpp   # cp / mv / tar / md5sum 模拟与真实文件执行引擎
│       └── rate_sparkline.hpp / .cpp # 实时瞬时/滑动平均速率与限速参考线绘图控件
└── tests/
    ├── test_calc_welford.c          # Welford 数值稳定性、>4GiB、0 字节、未知总量与格式化单测
    ├── test_pause_resume.c          # 暂停时长扣除、事件派发与零堆分配快照单测
    ├── test_concurrency_tsan.cpp    # 8 生产者 + 2 消费者 + 回调内反向控制并发压测
    ├── test_transfer_backpressure.c # 文件零拷贝、稀疏写与管道 FIONREAD 背压测试
    ├── test_cancel_latency.c        # 阻塞管道读毫秒级无信号取消延迟测试
    ├── test_ndjson_and_watch.c      # NDJSON FD/Socket 输出与 Linux FD 监控测试
    ├── test_duplex_control.c        # 双工 Socket JSON 指令与 cmd_ack 测试
    └── test_cli_e2e.c               # pvui-cli 端到端命令行与远程取消测试
```

---

## 编译构建

### 环境要求

* **CMake**：>= 3.16
* **C 编译器**：支持 C99（如 GCC 9+、Clang 10+）
* **C++ 编译器**（仅启用测试、示例或使用 `pvu.hpp` 时需要）：支持 C++17
* **系统依赖**：POSIX Threads（`pthread`）与标准数学库（`libm`）
  * Linux 平台下完整支持 `eventfd`、`copy_file_range`、`FIONREAD` 与 `/proc` FD 监控；其他 POSIX 系统自动回退到 `pipe` 唤醒与 `watch_stub`。

### CMake 构建选项

| 选项 | 默认值 | 说明 |
| :--- | :---: | :--- |
| `PVU_BUILD_SHARED` | `OFF` | `ON` 构建共享库 `libpvui.so`；`OFF` 构建静态库 `libpvui.a` |
| `PVU_ENABLE_ADAPTERS` | `ON` | 是否编译内置流传输与进程监控适配器（`transfer.c`、`watch_*.c`） |
| `PVU_ENABLE_NDJSON` | `ON` | 是否编译 NDJSON 与双工控制 Sink（`ndjson_sink.c`） |
| `PVU_BUILD_CLI` | `ON` | 是否编译命令行工具 `pvui-cli`（依赖适配器与 NDJSON） |
| `PVU_BUILD_TESTS` | `ON` | 是否构建单元测试可执行文件并注册至 CTest |
| `PVU_BUILD_EXAMPLES` | `ON` | 是否构建 `examples/` 中的示例程序 |
| `PVU_BUILD_QT_DEMO` | `ON` | 检测到 Qt5/Qt6 `Widgets` 时自动构建 `pvui_qt_demo` 图形演示程序 |

### 构建、测试与安装命令

```bash
# 1. 默认构建（静态库 + 适配器 + NDJSON + pvui-cli + 测试 + 示例）
cmake -S . -B build -G Ninja
cmake --build build

# 2. 运行全部单元测试（8 项 CTest）
cd build && ctest --output-on-failure

# 3. 查看 CLI 帮助或运行示例程序
./pvui-cli --help
./c_basic_progress
./cpp_ndjson_cli

# 4. 启动 Qt GUI 演示程序（可视化模拟/执行 cp, mv, tar, md5sum）
./examples/qt_ops_demo/pvui_qt_demo
# 无头环境自测：
QT_QPA_PLATFORM=offscreen ./examples/qt_ops_demo/pvui_qt_demo --self-test
```

其他常见构建方式：

```bash
# 构建动态库（可见符号通过 PVU_API 导出）
cmake -S . -B build-shared -DPVU_BUILD_SHARED=ON
cmake --build build-shared

# 仅构建核心进度计算引擎（最小裁剪，关闭适配器、NDJSON 与 CLI）
cmake -S . -B build-core -DPVU_ENABLE_ADAPTERS=OFF -DPVU_ENABLE_NDJSON=OFF
cmake --build build-core

# 安装库、pvui-cli、头文件、pvuiConfig.cmake 与 pvui.pc
cmake --install build --prefix /usr/local
```

---

## CLI 工具（`pvui-cli`）指令说明

`pvui-cli` 提供类似 `pv` 的命令行体验，同时原生支持结构化 NDJSON 流与双工 Unix Socket 控制，方便脚本或外部 GUI 子进程调度。

### 1. 命令行参数清单

#### 通用选项
| 参数 | 说明 |
| :--- | :--- |
| `-h`, `--help` | 打印帮助信息与指令示例并退出 |
| `-V`, `--version` | 打印 `pvui-cli` 版本与 `libpvui` ABI 版本并退出 |
| `-N`, `--name <NAME>` | 设置会话/任务展示名称 |
| `-q`, `--quiet` | 静默模式，抑制默认人类可读文本输出 |

#### 进度与 UI 输出选项
| 参数 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `--json` | `关闭` | 输出单行 NDJSON 事件流而非人类可读文本 |
| `--progress-fd <FD>` | `stderr (2)` | 将文本或 `--json` 进度输出重定向到独立文件描述符（避免污染 `stdout`/`stderr`） |
| `--socket <PATH>` | `无` | 连接 `AF_UNIX` 服务端 Socket 并单向推送 NDJSON 事件 |
| `--duplex-socket <PATH>` | `无` | 连接 `AF_UNIX` 服务端 Socket，推送 NDJSON 事件同时接收 JSON 控制指令 |
| `-i`, `--interval <SEC>` | `0.1` | 进度刷新/推送周期（秒） |
| `-D`, `--delay-start <SEC>` | `0` | 首次进度展示延迟时间（秒） |
| `-A`, `--average-rate-window <SEC>` | `10` | 滑动窗口平均速率采样周期（秒） |
| `-W`, `--wait` | `关闭` | 收到首字节有效数据前不开始计时与展示 |
| `--unit <UNIT>` | `bytes` | 计量单位：`bytes`（1024）、`decimal`（1000）、`bits`、`lines`、`items` |

#### 传输控制选项
| 参数 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `-s`, `--size <SIZE>` | `自动探测` | 手动指定预期总大小（支持 `K/M/G/T`、`Ki/Mi/Gi/Ti` 按 1024，或 `KB/MB/GB/TB` 按 1000） |
| `-L`, `--rate-limit <RATE>` | `不限速` | 限制传输速率（单位/秒，支持同 `-s` 的大小后缀） |
| `-B`, `--buffer-size <SIZE>` | `256 KiB` | 传输缓冲区大小 |
| `-o`, `--output <FILE>` | `stdout` | 写入到指定文件（`-` 表示标准输出） |
| `-S`, `--stop-at-size` | `关闭` | 达到 `-s` 指定总量后停止读取 |
| `-O`, `--sparse` | `关闭` | 可寻址输出上遇到全零块时执行 `lseek` 稀疏留洞 |
| `-Y`, `--sync` | `关闭` | 每次写入后执行 `fdatasync()` |
| `-X`, `--discard` | `关闭` | 仅读取并统计进度，丢弃输出数据 |
| `-E`, `--skip-errors <N>` | `0` | 最多跳过 `N` 次连续读错误 |
| `--no-zero-copy` | `关闭` | 禁用 `copy_file_range()` 零拷贝优化 |
| `--no-fionread` | `关闭` | 禁用管道 `FIONREAD` 未消费字节补偿 |

#### 进程 FD 监控选项（Linux）
| 参数 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `-d`, `--watchfd <PID[:FD]>` | `无` | 监控指定进程 `PID` 全部可观测 FD（不写 `:FD`），或仅监控指定 `PID:FD`；可多次指定 |
| `--linger <SEC>` | `1.0` | 被监控 FD 关闭后在快照中滞留展示的时长（秒） |

### 2. 退出码

| 退出码 | 含义 |
| :---: | :--- |
| `0` | 正常完成 |
| `1` | 运行时 I/O、Socket 连接或系统错误 |
| `2` | 命令行参数错误 |
| `3` | 被外部取消（收到 `cancel` 控制指令） |

### 3. 常用命令示例

```bash
# 1. 管道限速传输并在 stderr 输出人类可读进度
cat disk.iso | ./pvui-cli -s 4G -L 100M -N "disk.iso" > /dev/sdb

# 2. 通过独立 FD 3 输出 NDJSON（不污染 stdout 数据流与 stderr 错误日志）
./pvui-cli --json --progress-fd 3 -o dst.img src.img 3>progress.ndjson

# 3. 连接双向控制 Socket，允许外部 GUI 随时暂停、改速或取消
./pvui-cli -o backup.tar.zst --duplex-socket /tmp/pvui.sock source.tar.zst

# 4. 监控正在运行的外部进程 (PID=12345) 所有打开文件的读写进度并输出 JSON
./pvui-cli -d 12345 --json -i 0.2
```

---

## NDJSON 事件与 Socket 双向控制指令协议

当挂载 `pvu_sink_ndjson_attach_fd()`、`pvu_sink_ndjson_attach_socket()`、`pvu_sink_ndjson_attach_duplex_socket()` 或在 CLI 中传入 `--json` / `--socket` / `--duplex-socket` 时，协议均采用 **换行分隔 JSON（NDJSON，每行一条完整 JSON）**。

### 1. 服务端下发事件类型（`event` 字段）

* `started`：会话首次启动（进入 `running`）
* `progress`：周期性进度快照（或响应 `snapshot` 指令主动触发）
* `item_added`：新增子项（如多文件或 `-d` 发现新打开 FD）
* `item_closed`：子项完成/关闭
* `paused` / `resumed`：会话已暂停 / 已恢复
* `rate_changed`：限速阈值已更新
* `finished`：会话最终结束（`is_final: true`，含完整统计量 `rate_min`/`rate_max`/`rate_stddev`）
* `error`：子项发生错误（附带 `error_code`、`os_errno`、`error_message`）
* `cmd_ack`：双工 Socket 对控制指令的确认回执

### 2. 双工 Socket 控制指令集（Client -> `libpvui`）

通过 `--duplex-socket` 或 `pvu_sink_ndjson_attach_duplex_socket()` 建立连接后，第三方 UI 可随时向 Socket 写入单行 JSON 控制指令（以 `\n` 结尾）：

| 指令 JSON | 作用 | 说明 |
| :--- | :--- | :--- |
| `{"cmd":"pause"}` | 暂停传输/监控 | 冻结有效计时，工作线程阻塞等待恢复或取消 |
| `{"cmd":"resume"}` | 恢复运行 | 自动扣除暂停时长，继续传输与计时 |
| `{"cmd":"cancel"}` | 立即取消 | 通过无信号唤醒句柄毫秒级中断阻塞 I/O，`pvui-cli` 返回退出码 `3` |
| `{"cmd":"set_rate_limit","value":1048576}` | 动态调整限速 | 单位为 `unit/s`（`0` 表示解除限速） |
| `{"cmd":"set_emit_interval_ms","value":50}` | 动态修改刷新周期 | 单位为毫秒 |
| `{"cmd":"snapshot"}` | 主动请求一次快照 | 立即触发一条 `progress` 事件，绕过常规节流间隔 |

每条控制指令都会立即返回一行 `cmd_ack` 回执，例如：

```json
{"event":"cmd_ack","cmd":"pause","ok":true,"status":0}
{"event":"cmd_ack","cmd":"unknown_cmd","ok":false,"status":-7}
```

---

## 使用与第三方 UI 接入

### 1. 在外部工程中引入

**方式 A：CMake 子目录或已安装包**

```cmake
# 若通过源码目录引入：
add_subdirectory(path/to/libpvui)
# 或已安装后引入：
# find_package(pvui CONFIG REQUIRED)

# 纯 C 项目链接：
target_link_libraries(my_c_app PRIVATE pvui::pvui)

# C++17 项目链接（包含 pvu.hpp 头文件与 cxx_std_17 编译特性）：
target_link_libraries(my_cpp_ui PRIVATE pvui::pvui_cpp)
```

**方式 B：pkg-config**

```bash
cc my_app.c $(pkg-config --cflags --libs pvui) -o my_app
```

### 2. 快速上手示例

#### (1) C99 基础接入（Push 回调 + 格式化显示）

```c
#include "pvu/pvu.h"
#include <stdio.h>

static void on_event(const pvu_event_t *ev, void *user_data) {
    (void)user_data;
    const pvu_item_snapshot_t *agg = &ev->snapshot->aggregate;

    char bytes_str[48], rate_str[48], eta_str[48];
    pvu_format_bytes((double)agg->current, agg->unit, bytes_str, sizeof(bytes_str));
    pvu_format_rate(agg->avg_rate, agg->unit, rate_str, sizeof(rate_str));
    pvu_format_eta(agg->eta_sec, agg->eta_valid, eta_str, sizeof(eta_str));

    printf("[ev=%d] %.1f%% (%s) | %s | ETA %s\n",
           (int)ev->type,
           agg->size_known ? agg->percentage : 0.0,
           bytes_str, rate_str, eta_str);
}

int main(void) {
    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.session_name     = "UploadTask";
    scfg.emit_interval_ms = 100;

    pvu_session_t session = NULL;
    pvu_session_create(&scfg, &session);

    uint64_t lid = 0;
    pvu_session_add_listener(session, on_event, NULL, &lid);

    pvu_item_config_t icfg;
    pvu_item_config_init(&icfg);
    icfg.label      = "package.tar.zst";
    icfg.total      = 1024ULL * 1024ULL * 10ULL;
    icfg.size_known = true;

    pvu_item_t item = NULL;
    pvu_session_add_item(session, &icfg, &item);

    pvu_item_advance(item, 1024ULL * 1024ULL);

    pvu_item_finish(item);
    pvu_session_finish(session);
    pvu_session_destroy(session);
    return 0;
}
```

#### (2) C++17 RAII 接入（`pvu::Session` + `pvu::ScopedTask`）

```cpp
#include "pvu/pvu.hpp"

void run_job() {
    pvu::Session session("ModelDownload", 100);

    session.on_event([](pvu_event_type_t type, uint64_t, const pvu_snapshot_t& raw) {
        pvu::Snapshot owned(&raw);
        // 投递至 Qt/GTK UI 线程处理
        (void)type;
    });

    {
        pvu::ScopedTask task(session.add_item("weights.safetensors", 512ULL * 1024 * 1024));
        task.item().advance(1024 * 1024);
    }

    session.finish();
}
```

### 3. 第三方 UI 框架接入模式建议

| UI 类型 | 推荐接入模式 | 核心注意事项 |
| :--- | :--- | :--- |
| **Qt / GTK / WinUI（事件循环驱动）** | **Push 模式**（`on_event`） | `pvu_event_t::snapshot` 仅在回调期间有效；在回调内用 `pvu::Snapshot(&raw)`（或 `pvu_snapshot_clone`）深拷贝后通过 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` / `g_idle_add` 投递给 UI 线程。 |
| **Dear ImGui / SDL / 游戏引擎（每帧渲染）** | **Pull 模式**（`take_snapshot`） | 每帧调用一次 `session.take_snapshot()` 读取一致性聚合进度 `snap.aggregate()` 与子项列表 `snap.items()`；或对单任务使用零堆分配 `pvu_item_read_snapshot()`。 |
| **Electron / Tauri / Web / Python（跨进程）** | **NDJSON / 双工 Socket 或 `pvui-cli`** | 挂载 `pvu_sink_ndjson_attach_duplex_socket()` 或直接启动 `pvui-cli --duplex-socket ...`，前后端通过单行 JSON 双向通信。 |

**不确定态（未知总大小）渲染约定**：
* 当 `item.size_known == false` 时，`item.percentage` 固定为 `-1.0`、`item.eta_valid` 固定为 `false`。
* UI 层应据此切换进度条为 **Indeterminate / Marquee** 滚动动画（例如 Qt 调用 `progressBar->setRange(0, 0)`），同时仍可正常展示 `current`、`rate` 和 `elapsed_sec`。

---

## 完整 C / C++ API 操作清单

### 1. 会话配置与生命周期

| C API | C++ (`pvu::Session`) | 说明 | 对应 `pv` 概念 |
| :--- | :--- | :--- | :--- |
| `pvu_abi_version()` / `pvu_version_string()` | — | 查询库版本与 ABI 兼容号 | `-V` |
| `pvu_session_config_init(&cfg)` | 构造函数默认初始化 | 填充默认配置（`emit_interval_ms=100`, `avg_window_sec=10` 等） | 全局默认值 |
| `pvu_session_create(&cfg, &sess)` | `Session(name, interval)` | 创建隔离的进度会话实例 | 单次运行实例 |
| `pvu_session_destroy(sess)` | `~Session()` | 等待在途回调并安全销毁会话及全部监听器 | 资源释放 |
| `pvu_session_finish(sess)` | `finish()` | 结束全部未关闭子项并派发 `PVU_EVENT_FINISHED` 终态统计 | 传输结束汇总 |

### 2. 子项管理与进度上报（Producer）

| C API | C++ (`pvu::Item` / `Session`) | 说明 | 对应 `pv` 概念 |
| :--- | :--- | :--- | :--- |
| `pvu_item_config_init(&cfg)` | — | 初始化子项配置结构体 | — |
| `pvu_session_add_item(sess, &cfg, &it)` | `session.add_item(...)` | 添加子项并触发 `PVU_EVENT_ITEM_ADDED` | 多进度条条目 |
| `pvu_session_remove_item(sess, it)` | `session.remove_item(it)` | 移除子项 | 过期 FD 清理 |
| `pvu_item_advance(it, delta)` | `item.advance(delta)` | 增量上报已完成量（热路径） | 读取字节累加 |
| `pvu_item_set_current(it, cur)` | `item.set_current(cur)` | 设置当前绝对进度值 | FD 偏移量更新 |
| `pvu_item_set_total(it, total, known)` | `item.set_total(total, known)` | 动态设置总量或切换未知总量态 | `-s` |
| `pvu_item_set_buffered(it, unconsumed)` | `item.set_buffered(n)` | 设置已提交缓冲/管道但未消费的滞留量 | `FIONREAD` 补偿 |
| `pvu_item_set_ratios(it, buf, io)` | `item.set_ratios(buf, io)` | 上报内部缓冲填充比与输入/输出比率 | `-T` / `%{ratio}` |
| `pvu_item_set_label(it, label)` | `item.set_label(label)` | 动态修改子项展示名称 | `-N` |
| `pvu_item_finish(it)` / `pvu_item_fail(...)` | `item.finish()` / `fail(...)` / `ScopedTask` | 标记子项完成或失败，触发对应事件 | 单项结束/报错 |

### 3. 反向控制指令（UI -> Worker / 适配器）

| C API | C++ (`pvu::Session`) | 说明 | 对应 `pv` 概念 |
| :--- | :--- | :--- | :--- |
| `pvu_session_pause(sess)` | `pause()` | 暂停会话并冻结有效耗时 | `SIGTSTP` 暂停 |
| `pvu_session_resume(sess)` | `resume()` | 恢复运行并累加扣除暂停时长 | `SIGCONT` 恢复 |
| `pvu_session_cancel(sess)` | `cancel()` | 设取消标志并通过唤醒句柄立即打断阻塞 I/O | `SIGINT`/`SIGTERM` |
| `pvu_session_is_paused(sess)` / `is_cancelled(sess)` | `is_paused()` / `is_cancelled()` | 无锁原子查询当前暂停/取消状态 | — |
| `pvu_session_set_rate_limit(sess, limit)` | `set_rate_limit(limit)` | 运行期动态限速（`0` 取消限速） | `-R -L` |
| `pvu_session_set_emit_interval_ms(sess, ms)` | `set_emit_interval_ms(ms)` | 运行期动态调整事件推送间隔 | `-R -i` |
| `pvu_session_wait_if_paused(sess, timeout_ms)` | `wait_if_paused(ms)` | 供自定义 Worker 在暂停时阻塞等待恢复或取消 | — |
| `pvu_session_throttle_acquire(sess, units)` | `throttle_acquire(units)` | 供自定义 Worker 按令牌桶限速消耗配额 | `-L` 令牌桶 |

### 4. 快照读取、事件监听与 Sink（Consumer）

| C API | C++ | 说明 |
| :--- | :--- | :--- |
| `pvu_session_add_listener(...)` / `remove_listener(...)` | `on_event(...)` / `remove_listener(...)` | 注册/注销 Push 回调（防自锁、无锁派发） |
| `pvu_session_take_snapshot(sess, &snap)` | `take_snapshot()` -> `pvu::Snapshot` | Pull 模式抓取一致性完整快照 |
| `pvu_snapshot_clone(src, &dst)` / `pvu_snapshot_free(snap)` | `Snapshot(&raw)` RAII 自动管理 | 深拷贝与单次释放快照 |
| `pvu_item_read_snapshot(it, &snap, buf, sz)` | — | 零堆分配读取单子项快照 |
| `pvu_sink_ndjson_attach_fd(...)` | `attach_ndjson_fd(fd)` | 将 NDJSON 事件输出到指定 FD |
| `pvu_sink_ndjson_attach_socket(...)` | `attach_ndjson_socket(path)` | 连接 Unix Socket 单向推送 NDJSON |
| `pvu_sink_ndjson_attach_duplex_socket(...)` | `attach_ndjson_duplex_socket(path)` | 连接 Unix Socket 推送 NDJSON 并接收 JSON 控制指令 |
| `pvu_format_bytes()` / `pvu_format_rate()` / `pvu_format_eta()` | 可直接调用 C 函数 | 线程安全人类可读格式化辅助函数 |

### 5. 高级适配器

| C API | 说明 | 对应 `pv` 能力 |
| :--- | :--- | :--- |
| `pvu_transfer_config_init()` / `pvu_transfer_run()` | FD 或自定义流读写传输，支持 `copy_file_range`、`FIONREAD`、稀疏写、限速与无信号取消 | `pv` 主传输循环 |
| `pvu_watch_config_init()` / `pvu_watch_run()` | 外部进程 `PID` / `PID:FD` 实时进度观测（Linux `/proc`） | `pv -d PID[:FD]` |

---

## LICENSE

本项目基于 **MIT License** 开源发布，完整许可文本见 [LICENSE](./LICENSE)。

`libpvui` 为洁净室独立实现的 C/C++ 库，不引用或链接 `pv`（GPLv3+）源码，可自由用于开源及闭源商业软件的静态链接、动态链接、修改与再分发。
