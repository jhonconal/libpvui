# 通用 C/C++ 进度追踪与 UI 接入接口设计方案（libpvui）

> **文档定位**：本文档参考 `pv-1.12.7`（Pipe Viewer）的速率统计、滑动窗口平滑、管道滞留补偿与进程描述符监控设计，采用 **Clean-Room（洁净室）** 方式重新设计一套独立、可嵌入式、跨平台友好的通用 C/C++ 进度追踪与 UI 接入 SDK（以下命名为 **`libpvui`**，C 前缀 `pvu_`，C++ 命名空间 `pvu`）。
>
> **建议许可协议**：MIT / Apache-2.0（完全脱离 `pv` 的 GPLv3+ 传染限制，允许任意开源或商业闭源第三方 UI 直接静态/动态链接）。

---

## 目录

- [第 1 章：背景与设计目标](#第-1-章背景与设计目标)
- [第 2 章：对标 pv-1.12.7 的架构借鉴与重构对照](#第-2-章对标-pv-1127-的架构借鉴与重构对照)
- [第 3 章：总体分层架构与核心流程](#第-3-章总体分层架构与核心流程)
- [第 4 章：核心数据模型与 ABI 兼容性设计](#第-4-章核心数据模型与-abi-兼容性设计)
- [第 5 章：通用 C 接口设计（`include/pvu/pvu.h`）](#第-5-章通用-c-接口设计includepvupvuh)
- [第 6 章：现代 C++17 封装层设计（`include/pvu/pvu.hpp`）](#第-6-章现代-c17-封装层设计includepvupvuhpp)
- [第 7 章：核心算法与并发/线程安全设计](#第-7-章核心算法与并发线程安全设计)
- [第 8 章：第三方 UI 接入示例](#第-8-章第三方-ui-接入示例)
- [第 9 章：推荐项目目录结构、构建与测试验证方案](#第-9-章推荐项目目录结构构建与测试验证方案)

---

## 第 1 章：背景与设计目标

### 1.1 背景

`pv` 是 Unix/Linux 生态中极具代表性的流式进度观测工具，其内部积累了大量经过长期实战验证的工程细节：例如防抖瞬时速率计算、环形缓冲滑动窗口平均速率、管道未消费字节（`FIONREAD`）回溯、未知总量时的不确定态进度指示，以及通过 `/proc/<pid>/fdinfo` 监控任意外部进程读写进度的能力。

然而，`pv` 本身是一个**面向终端（TTY）的 CLI 可执行程序**，直接将其改造为第三方 GUI 控件的数据源存在天然障碍：
1. 存在进程级全局状态（如信号处理器中的全局指针 `pv_sig_state`）与全局终端状态管理；
2. 强耦合 POSIX 信号（`SIGALRM` / `SIGTTOU` / `SIGWINCH` / `SIGUSR1` / `SIGUSR2`）与 `termios` 属性，极易与 GUI 框架的事件循环或宿主进程信号策略冲突；
3. 仅支持输出面向人类阅读的终端文本、`dialog` 整数或 OSC 9;4 转义序列，缺乏结构化数据快照与生命周期事件；
4. 采用 GPLv3+ 许可，限制了非 GPL 商业/开源桌面软件的库级集成。

因此，最佳实践是**借鉴 `pv` 的数学模型、缓冲补偿与系统观测思想，从零重新设计一套标准 C/C++ 库接口**，使任意第三方 UI（Qt、GTK、Dear ImGui、WinUI、macOS AppKit/SwiftUI、Electron/Tauri、Python/Rust FFI）都能以极低成本接入专业级的进度显示能力。

### 1.2 核心设计目标

1. **C99 ABI 为核心 + C++17 Header-Only RAII 封装**
   - 核心二进制接口严格使用标准 C99 导出，不依赖 C++ 名称修饰（Name Mangling）与 STL ABI，天然兼容 C、C++ 及 Rust / Python (`ctypes`/`cffi`) / Go (`cgo`) / C# (`P/Invoke`)。
   - 面向现代 C++ 开发者提供零额外二进制依赖的 `pvu.hpp`，提供 RAII 资源管理、`std::function` 回调和强类型封装。
2. **零全局可变状态、零信号接管、零终端依赖**
   - 所有运行时状态均封装在独立的 `pvu_session_t` 实例中，单进程内可安全并发运行数十上百个独立进度会话（例如多文件并行下载/复制队列）。
   - 不注册任何进程级信号处理器，不读写 `termios`，不向 `stdout`/`stderr` 硬编码输出文本。
3. **数据源 / 计算引擎 / UI 桥接三层彻底解耦**
   - **纯进度追踪模式**：任何业务代码（文件拷贝、HTTP 下载、模型推理、压缩打包、数据库迁移）只需调用 `pvu_item_advance()` / `pvu_item_set_current()` 上报数字即可获得完整的速率、平滑平均速率、方差与 ETA。
   - **内置适配器模式**：开箱提供类似 `pv` 的“流传输引擎（限速/零拷贝/管道补偿）”与“外部进程 FD 监控器”，不愿重复造轮子的业务可直接调用。
4. **Push + Pull 双消费模型**
   - **Push（节流事件回调）**：适合事件驱动型 UI（Qt 信号槽、GTK `g_idle_add`、WebSocket 推送），在更新到达且满足采样周期时异步/工作线程回调通知，避免 UI 消息队列洪水。
   - **Pull（随时快照读取）**：适合帧驱动型 UI（Dear ImGui、SDL、游戏引擎 HUD），每帧以无阻塞/极短锁方式拉取当前一致快照。
5. **原始数值优先、语义严格无歧义**
   - 接口始终传递精确的 `uint64_t` / `double` 原始数值（字节数、行数、毫秒、速率 bps），UI 层自主决定千进制（KB/MB）或二进制（KiB/MiB）、本地化格式与主题渲染；同时提供纯函数式格式化工具供快速原型使用。
   - **显式区分已知总量与未知总量**：使用独立的 `size_known` / `indeterminate` 布尔标记，彻底杜绝 `pv` 在未知大小时让 `percentage` 在 `0~200` 间来回震荡所导致的语义污染。
6. **原生支持多子项与聚合进度（Multi-Item / Composite Progress）**
   - 一个 `Session` 内可动态增删多个 `Item`（例如多文件传输、压缩包条目、或监控某个 PID 下所有活跃 FD），同时向上聚合总进度，向下保留每个子项的独立速率、状态与路径。

---

## 第 2 章：对标 pv-1.12.7 的架构借鉴与重构对照

下表系统梳理了 `pv-1.12.7` 中的核心机制及其在本设计方案中的演进与重构策略：

| 维度 | `pv-1.12.7` 原实现机制 | 本方案（`libpvui`）重构与改进 |
| :--- | :--- | :--- |
| **1. 状态封装** | `pvstate_s` 虽集中了状态，但与 `signal.c` 中的全局指针 `pv_sig_state` 及 `display.c` 静态变量耦合，单进程仅支持单一实例 | **100% 实例隔离**：全部状态收口于不透明句柄 `pvu_session_t` 与 `pvu_item_t`，无任何静态可变全局变量，支持单进程多任务高并发 |
| **2. 速率与平滑算法** | `calc.c` 中 `pv_calculate_transfer_rate()` 在时间差 `<= 0.01s` 时累积字节防抖；并用环形缓冲区（`history_interval` 为 1s 或 5s）计算窗口平均速率 | **保留并参数化**：保留最小采样间隔防抖与环形历史窗口平滑算法，且允许通过 `pvu_session_config_t` 配置防抖阈值与滑动窗口时长（默认 10s） |
| **3. 统计方差算法** | `calc.c` 累积 `rate_sum` 与 `ratesquared_sum`，结束时以 `E[X^2] - (E[X])^2` 计算方差 | **Welford 在线算法**：使用单趟数值稳定的 Welford 增量方差算法，避免长耗时或高速传输下浮点数平方和溢出或精度丢失（灾难性相消） |
| **4. 暂停时间扣除** | 通过 `SIGTSTP`/`SIGCONT` 捕获挂起时间并累加至 `total_stoppage_time`，从 `CLOCK_MONOTONIC` 差值中扣除 | **显式状态机计时**：提供线程安全的 `pvu_session_pause()` / `pvu_session_resume()`，由引擎基于单调时钟精确累加 `paused_ns`，跨平台支持 Windows/Linux/macOS |
| **5. 未知总量处理** | `control->size <= 0` 时，每次刷新让 `percentage` 步进 `+2` 并在 `0~200` 循环回绕供终端字符条来回移动 | **语义严格分离**：未知总量时 `size_known = false`（即 `indeterminate = true`），`percentage = -1.0`（或 `NaN` 可选），`eta_valid = false`；GUI 控件据此直接切换为 Marquee/Spinner 不确定态 |
| **6. 管道缓冲回溯** | `loop.c` 利用 `ioctl(FIONREAD)` 查询输出管道中尚未被下游消费的字节数 `written_but_not_consumed`，修正已确认进度 | **通用化为 `buffered_unconsumed`**：保留 `FIONREAD` 逻辑在流传输适配器中自动生效，同时开放 `pvu_item_set_buffered()` 供异步写入器/网络发送队列上报“已提交内核/队列但未确认”的量 |
| **7. 零拷贝传输优化** | `transfer.c` 根据 FD 类型自动择优使用 `copy_file_range()`、`splice()` 或 `read/write`，支持稀疏写与 `O_DIRECT` | **可选策略保留在适配器层**：将零拷贝传输引擎下沉为独立可选模块 `pvu_transfer_run()`，并通过配置项开关零拷贝、限速与稀疏输出，且与 UI 统计完全解耦 |
| **8. 外部进程监控** | `watchpid.c` 在 Linux 读取 `/proc/<pid>/fd` 与 `/proc/<pid>/fdinfo/<fd>` 的 `pos:`，在 macOS 调用 `libproc` | **统一抽象为 Process Watcher 适配器**：将跨平台 FD 扫描封装为 `pvu_watch_run()`，将每个监控到的 FD 映射为一个带 `os_pid`/`os_fd`/`resource_path` 的 `pvu_item_t`，支持 FD 关闭后的 UI 滞留展示期 |
| **9. 中断与取消机制** | 依赖 `setitimer(ITIMER_REAL)` 触发 `SIGALRM` 打断阻塞 `write/splice` 以周期刷新显示，以及 `SIGINT/SIGTERM` 设退出标志 | **无信号超时 + 唤醒句柄**：使用 `poll()` / `ppoll()` + `eventfd`（或自建 pipe / Windows Event）配合原子标志 `cancel_requested`，实现毫秒级、线程安全、零信号污染的阻塞 I/O 打断 |
| **10. 多实例并发与许可** | GNU GPLv3+，且终端输出与进程绑定 | **MIT / Apache-2.0 洁净室设计**，天然支持多实例并发，面向库级集成与跨语言绑定 |

---

## 第 3 章：总体分层架构与核心流程

### 3.1 四层解耦架构

整个 SDK 划分为**数据源层（Producers）**、**核心引擎层（Core Engine）**、**桥接与导出层（UI Bridge / Sinks）**以及**第三方 UI 消费层（Third-Party UIs）**。核心引擎完全独立于操作系统特定 I/O 适配器，确保纯逻辑进度上报可在任何平台（含嵌入式、桌面、服务端）以零系统调用方式工作。

```mermaid
flowchart TD
    subgraph P["1. 数据源与适配器层 (Producers & Adapters)"]
        P1["业务自定义任务 (下载 / 编解码 / 批处理)"]
        P2["流传输适配器 (pvu_transfer_run)"]
        P3["进程 FD 监控适配器 (pvu_watch_run)"]
    end

    subgraph C["2. 核心计算引擎层 (Core Engine - libpvui)"]
        C1["会话与子项管理器 (Session / Item Registry)"]
        C2["单调时钟与暂停计时器 (Clock & Pause Accumulator)"]
        C3["速率 / 滑动窗口 / Welford 统计引擎"]
        C4["节流调度与原子快照构建器 (Throttle & Snapshot)"]
        C5["双向控制状态机 (Pause / Resume / Cancel / RateLimit)"]
    end

    subgraph B["3. UI 桥接与传输层 (UI Bridge & Sinks)"]
        B1["Push 事件回调 (pvu_event_cb)"]
        B2["Pull 快照拉取 (pvu_session_take_snapshot)"]
        B3["NDJSON / Unix Socket Sink (跨进程流)"]
        B4["C++17 RAII 封装 (pvu.hpp)"]
    end

    subgraph U["4. 第三方 UI 消费层 (Third-Party UIs)"]
        U1["Qt / GTK (事件队列异步更新)"]
        U2["Dear ImGui / SDL (每帧 Pull 渲染)"]
        U3["Electron / Tauri / Web / Python (IPC 或 FFI)"]
    end

    P1 -->|"pvu_item_advance / set_current"| C1
    P2 -->|"字节计数与 FIONREAD 补偿"| C1
    P3 -->|"多 FD 位置扫描"| C1

    C1 --> C2
    C2 --> C3
    C3 --> C4
    C5 -.->|"暂停 / 取消 / 限速读取"| P2
    C5 -.->|"状态变更通知"| C4

    C4 -->|"达到 emit_interval 或状态跃迁"| B1
    C4 -->|"按需一致拷贝"| B2
    B1 --> B3
    B1 --> B4
    B2 --> B4

    B4 --> U1
    B2 --> U2
    B3 --> U3
    U1 -.->|"UI 按钮反向控制"| C5
    U2 -.->|"UI 控件反向控制"| C5
```

### 3.2 会话与进度项状态机

每个 `Session` 及其内部的每个 `Item` 遵循严格定义的状态机。状态跃迁会**立即绕过常规节流间隔**触发状态变更事件，确保 UI 第一时间感知暂停、完成、取消或错误。

```mermaid
stateDiagram-v2
    [*] --> IDLE: pvu_session_create() / add_item()
    IDLE --> RUNNING: 首次上报进度或显式 start
    RUNNING --> PAUSED: pvu_session_pause()
    PAUSED --> RUNNING: pvu_session_resume()
    RUNNING --> COMPLETED: pvu_item_finish() / 传输达 EOF
    PAUSED --> CANCELLED: pvu_session_cancel()
    RUNNING --> CANCELLED: pvu_session_cancel()
    RUNNING --> FAILED: pvu_item_fail() / I/O 致命错误
    PAUSED --> FAILED: 外部不可恢复错误
    COMPLETED --> [*]
    CANCELLED --> [*]
    FAILED --> [*]
```

### 3.3 Push/Pull 双模交互与反向控制时序

下图展示了一个典型场景：后台工作线程推进进度、Push 回调节流派发至 Qt 主线程、每帧渲染线程主动 Pull 快照，以及用户点击“暂停/取消”按钮后的反向控制流：

```mermaid
sequenceDiagram
    participant UI as "UI 主线程 (Qt / ImGui)"
    participant S as "pvu_session_t (Core Engine)"
    participant W as "后台工作线程 (Producer / Transfer)"

    UI->>S: pvu_session_create(&cfg, &session)
    UI->>S: pvu_session_add_listener(session, on_event, ui_ctx, &lid)
    UI->>W: 启动后台任务线程 (传入 session / item)

    loop 高频数据推进 (如每 64KB~512KB)
        W->>S: pvu_item_advance(item, delta_bytes)
        Note right of S: 热路径仅做原子/短锁累加，未达 emit_interval_ms 则直接返回
        alt 达到 emit_interval_ms (如 100ms)
            S->>S: 计算速率 / 窗口均值 / Welford / ETA 并生成快照
            S-->>UI: 触发 on_event(PROGRESS, snapshot) [已释放内部锁]
            Note left of UI: Qt 通过 QueuedConnection 投递至主线程更新 QProgressBar
        end
    end

    opt 帧驱动 UI (如 ImGui 每 16ms 渲染帧)
        UI->>S: pvu_session_take_snapshot(session, &snap)
        S-->>UI: 返回一致的聚合与子项快照
        UI->>S: pvu_snapshot_free(&snap)
    end

    UI->>S: 用户点击暂停: pvu_session_pause(session)
    S-->>UI: 立即触发 on_event(PAUSED, snapshot)
    W->>S: 下次调用检查到 PAUSED / rate_limit
    Note right of W: 阻塞等待 resume 或 cancel 唤醒事件

    UI->>S: 用户点击取消: pvu_session_cancel(session)
    S-->>W: 触发 eventfd/condvar 唤醒阻塞 I/O
    W->>S: pvu_item_finish / 退出循环
    S-->>UI: 触发 on_event(FINISHED, final_snapshot)
```

---

## 第 4 章：核心数据模型与 ABI 兼容性设计

为保证二进制兼容性（ABI Stability），所有公共配置结构体、快照结构体和回调数据均包含 `uint32_t struct_size` 和 `uint32_t abi_version`（或由专用的 `*_init()` 函数填充默认值），使未来新增字段时旧版调用方不会发生越界读取或崩溃。

### 4.1 枚举与基础类型

```c
#define PVU_ABI_VERSION_MAJOR 1u
#define PVU_ABI_VERSION_MINOR 0u
#define PVU_ABI_VERSION       ((PVU_ABI_VERSION_MAJOR << 16) | PVU_ABI_VERSION_MINOR)

/* 统一 API 返回状态码 */
typedef enum pvu_status_e {
    PVU_OK                  = 0,
    PVU_ERR_INVALID_ARG     = -1,
    PVU_ERR_NO_MEMORY       = -2,
    PVU_ERR_NOT_FOUND       = -3,
    PVU_ERR_INVALID_STATE   = -4,
    PVU_ERR_IO              = -5,
    PVU_ERR_CANCELLED       = -6,
    PVU_ERR_NOT_SUPPORTED   = -7,
    PVU_ERR_ABI_MISMATCH    = -8
} pvu_status_t;

/* 会话或子项生命周期状态 */
typedef enum pvu_state_e {
    PVU_STATE_IDLE      = 0,
    PVU_STATE_RUNNING   = 1,
    PVU_STATE_PAUSED    = 2,
    PVU_STATE_COMPLETED = 3,
    PVU_STATE_CANCELLED = 4,
    PVU_STATE_FAILED    = 5
} pvu_state_t;

/* 计量单位类型 */
typedef enum pvu_unit_e {
    PVU_UNIT_BYTES         = 0,  /* 二进制字节 (KiB/MiB/GiB, 1024) */
    PVU_UNIT_DECIMAL_BYTES = 1,  /* 十进制字节 (kB/MB/GB, 1000) */
    PVU_UNIT_BITS          = 2,  /* 比特率展示场景 (bps/Kbps/Mbps) */
    PVU_UNIT_LINES         = 3,  /* 文本行数 (对标 pv -l) */
    PVU_UNIT_ITEMS         = 4,  /* 离散任务数/文件数/帧数 */
    PVU_UNIT_CUSTOM        = 5   /* 自定义单位字符串 (见 unit_label) */
} pvu_unit_t;

/* Push 事件类型 */
typedef enum pvu_event_type_e {
    PVU_EVENT_STARTED       = 1, /* 会话开始运行 */
    PVU_EVENT_PROGRESS      = 2, /* 周期性进度更新 */
    PVU_EVENT_ITEM_ADDED    = 3, /* 新增子项 (如动态发现新文件/新 FD) */
    PVU_EVENT_ITEM_CLOSED   = 4, /* 子项结束或关闭 */
    PVU_EVENT_PAUSED        = 5, /* 会话暂停 */
    PVU_EVENT_RESUMED       = 6, /* 会话恢复 */
    PVU_EVENT_RATE_CHANGED  = 7, /* 限速阈值被外部修改 */
    PVU_EVENT_FINISHED      = 8, /* 会话全部结束 (含完成/取消/失败最终统计) */
    PVU_EVENT_ERROR         = 9  /* 发生非致命警告或致命错误 */
} pvu_event_type_t;
```

### 4.2 快照数据结构设计

快照结构完全由平铺的 POD（Plain Old Data）字段与字符串指针构成，方便零成本映射到任何语言绑定：

```c
/* 单个进度项的只读快照 */
typedef struct pvu_item_snapshot_s {
    uint32_t    struct_size;            /* sizeof(pvu_item_snapshot_t) */
    uint64_t    item_id;                /* 会话内唯一 ID (0 保留给 aggregate) */

    const char *label;                  /* 展示名称 (如文件名、阶段名、PID:FD)，非 NULL */
    const char *resource_path;          /* 关联资源路径 (可选，如 "/data/a.iso" 或 NULL) */
    const char *unit_label;             /* 自定义单位标签 (如 "frames", "files") */

    pvu_state_t state;                  /* 当前子项状态 */
    pvu_unit_t  unit;                   /* 计量单位 */

    /* --- 核心进度计数 (原始数值) --- */
    uint64_t    current;                /* 已完成的有效量 (已扣除 buffered_unconsumed) */
    uint64_t    total;                  /* 预期总量；当 size_known == false 时为 0 */
    uint64_t    initial_offset;         /* 起始偏移 (如断点续传或 watchfd 初始位置) */
    uint64_t    buffered_unconsumed;    /* 已写入缓冲/管道但尚未被下游消费的量 */

    bool        size_known;             /* true: 确定进度模式; false: 不确定态 (indeterminate) */
    double      percentage;             /* [0.0, 100.0]；当 size_known == false 时固定为 -1.0 */

    /* --- 时间与 ETA --- */
    double      elapsed_sec;            /* 有效运行时间 (已扣除 PAUSED 时长) */
    double      paused_sec;             /* 累计暂停时间 */
    double      eta_sec;                /* 预计剩余秒数；eta_valid == false 时为 -1.0 */
    int64_t     fin_timestamp_ms;       /* 预计完成 Unix 毫秒时间戳 (对标 pv --fineta)；无效为 -1 */
    bool        eta_valid;              /* 是否可有效估算 ETA (需 size_known 且 rate > 0) */

    /* --- 速率与统计指标 (单位: unit/sec) --- */
    double      rate;                   /* 瞬时速率 (或 final 时的全程平均速率) */
    double      avg_rate;               /* 滑动窗口平均速率 */
    double      rate_min;               /* 历史最小测量速率 */
    double      rate_max;               /* 历史最大测量速率 */
    double      rate_stddev;            /* 速率标准差 (Welford 算法) */
    uint64_t    measurements_taken;     /* 有效采样次数 */

    /* --- 高级扩展指标 (对标 pv -T / -M both / -d) --- */
    double      buffer_fill_ratio;      /* 内部缓冲填充比 [0.0, 1.0]，不适用时为 -1.0 */
    double      in_out_ratio;           /* 关联输入/输出比率 (如压缩比)，不适用时为 -1.0 */
    int64_t     os_pid;                 /* 外部监控 PID (不适用为 -1) */
    int32_t     os_fd;                  /* 外部监控 FD (不适用为 -1) */
    bool        closed;                 /* 对 watchfd 场景：FD 是否已关闭但处于滞留展示期 */

    /* --- 错误诊断 --- */
    pvu_status_t error_code;            /* 非 PVU_OK 表示该项出错 */
    int32_t      os_errno;              /* 关联系统 errno (无错误为 0) */
    const char  *error_message;         /* 可读错误描述 (无错误为 NULL) */
} pvu_item_snapshot_t;

/* 会话级一致快照 (包含聚合视图 + 所有子项列表) */
typedef struct pvu_snapshot_s {
    uint32_t                   struct_size;      /* sizeof(pvu_snapshot_t) */
    uint32_t                   abi_version;      /* PVU_ABI_VERSION */
    uint64_t                   sequence_no;      /* 单调递增快照序号，便于 UI 丢弃乱序消息 */
    int64_t                    timestamp_ns;     /* 单调时钟纳秒戳 */
    int64_t                    wall_time_ms;     /* 墙上时钟 Unix 毫秒戳 */

    pvu_state_t                session_state;    /* 会话整体状态 */
    bool                       is_final;         /* 是否为结束前最后一次快照 */
    bool                       cancel_requested; /* 是否已收到取消请求 */
    double                     rate_limit;       /* 当前限速值 (unit/s，0 表示不限速) */

    pvu_item_snapshot_t        aggregate;        /* 所有子项聚合后的总进度 (item_id == 0) */
    size_t                     item_count;       /* 子项数量 */
    const pvu_item_snapshot_t *items;            /* 子项数组 [0 .. item_count-1] */
} pvu_snapshot_t;
```

> [!IMPORTANT]
> **生命周期约定**：
> 1. 在 Push 回调 `pvu_event_cb(const pvu_event_t *event, void *user_data)` 中，`event->snapshot` 仅在**回调返回前**有效；若 UI（如 Qt 跨线程投递）需要异步使用数据，应自行拷贝结构内容，或直接调用内部提供的深拷贝函数 `pvu_snapshot_clone()` / `pvu_snapshot_free()`。
> 2. 在 Pull 模式 `pvu_session_take_snapshot()` 中，由库分配或填充调用方传入的快照内存，使用后调用 `pvu_snapshot_free()` 释放。

---

## 第 5 章：通用 C 接口设计（`include/pvu/pvu.h`）

以下为核心 C99 头文件接口原型设计（支持 `extern "C"`）：

```c
#ifndef PVU_H
#define PVU_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 动态库符号导出宏 (Windows/POSIX) */
#if defined(_WIN32) && defined(PVU_SHARED)
#  ifdef PVU_BUILDING
#    define PVU_API __declspec(dllexport)
#  else
#    define PVU_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) && (__GNUC__ >= 4)
#  define PVU_API __attribute__((visibility("default")))
#else
#  define PVU_API
#endif

typedef struct pvu_session_s *pvu_session_t;
typedef struct pvu_item_s    *pvu_item_t;

/* -------------------------------------------------------------------------
 * 1. 版本检查与会话配置
 * ------------------------------------------------------------------------- */

typedef struct pvu_session_config_s {
    uint32_t   struct_size;             /* 必须设为 sizeof(pvu_session_config_t) */
    uint32_t   abi_version;             /* 设为 PVU_ABI_VERSION */
    const char *session_name;           /* 会话名称，用于聚合项 label */
    pvu_unit_t default_unit;            /* 默认单位 */
    uint32_t   emit_interval_ms;        /* Push 回调最小节流间隔 (默认 100ms，最小 16ms) */
    uint32_t   delay_start_ms;          /* 首次渲染延迟 (对标 pv --delay-start，默认 0) */
    uint32_t   avg_window_sec;          /* 滑动窗口平均速率周期 (对标 pv -A，默认 10s) */
    double     debounce_interval_sec;   /* 瞬时速率最小采样时间阈值 (默认 0.01s) */
    double     initial_rate_limit;      /* 初始限速 (unit/s，0 表示不限速) */
    bool       wait_for_first_advance;  /* 收到首笔有效进度前不触发进度回调/计时 (对标 pv -W) */
} pvu_session_config_t;

PVU_API uint32_t     pvu_abi_version(void);
PVU_API const char  *pvu_version_string(void);
PVU_API void         pvu_session_config_init(pvu_session_config_t *cfg);

PVU_API pvu_status_t pvu_session_create(const pvu_session_config_t *cfg,
                                        pvu_session_t *out_session);
PVU_API void         pvu_session_destroy(pvu_session_t session);

/* -------------------------------------------------------------------------
 * 2. 子项管理与 Producer 进度上报接口 (线程安全)
 * ------------------------------------------------------------------------- */

typedef struct pvu_item_config_s {
    uint32_t   struct_size;
    const char *label;                  /* 展示名称 */
    const char *resource_path;          /* 可选资源路径 */
    pvu_unit_t unit;                    /* 单位 */
    const char *unit_label;             /* unit == PVU_UNIT_CUSTOM 时使用 */
    uint64_t   total;                   /* 总量 (0 表示未知，除非 size_known == true) */
    bool       size_known;              /* 是否已知总大小 (允许 total==0 且 size_known==true 代表空文件) */
    uint64_t   initial_offset;          /* 起始偏移 */
} pvu_item_config_t;

PVU_API void         pvu_item_config_init(pvu_item_config_t *cfg);

PVU_API pvu_status_t pvu_session_add_item(pvu_session_t session,
                                          const pvu_item_config_t *cfg,
                                          pvu_item_t *out_item);
PVU_API pvu_status_t pvu_session_remove_item(pvu_session_t session, pvu_item_t item);

/* 进度更新热路径接口 */
PVU_API pvu_status_t pvu_item_set_total(pvu_item_t item, uint64_t total, bool size_known);
PVU_API pvu_status_t pvu_item_set_current(pvu_item_t item, uint64_t current);
PVU_API pvu_status_t pvu_item_advance(pvu_item_t item, uint64_t delta);
PVU_API pvu_status_t pvu_item_set_buffered(pvu_item_t item, uint64_t buffered_unconsumed);
PVU_API pvu_status_t pvu_item_set_ratios(pvu_item_t item, double buffer_fill_ratio, double in_out_ratio);
PVU_API pvu_status_t pvu_item_set_label(pvu_item_t item, const char *label);

/* 子项结束态标记 (立即触发事件) */
PVU_API pvu_status_t pvu_item_finish(pvu_item_t item);
PVU_API pvu_status_t pvu_item_fail(pvu_item_t item, pvu_status_t err, int32_t os_errno, const char *msg);

/* 会话显式结束 (确保触发 PVU_EVENT_FINISHED 与最终统计快照) */
PVU_API pvu_status_t pvu_session_finish(pvu_session_t session);

/* -------------------------------------------------------------------------
 * 3. Consumer UI 消费接口 (Push 回调 + Pull 快照)
 * ------------------------------------------------------------------------- */

typedef struct pvu_event_s {
    uint32_t              struct_size;
    pvu_event_type_t      type;
    uint64_t              affected_item_id; /* 针对特定 item 事件时有效，否则为 0 */
    const pvu_snapshot_t *snapshot;         /* 当前一致快照 (仅回调作用域内有效) */
} pvu_event_t;

typedef void (*pvu_event_cb)(const pvu_event_t *event, void *user_data);

/* 注册或注销 Push 回调 (支持多个观察者/Sink 挂载) */
PVU_API pvu_status_t pvu_session_add_listener(pvu_session_t session,
                                              pvu_event_cb callback,
                                              void *user_data,
                                              uint64_t *out_listener_id);
PVU_API pvu_status_t pvu_session_remove_listener(pvu_session_t session, uint64_t listener_id);

/* Pull 模式：抓取当前一致快照 (调用方负责调用 pvu_snapshot_free 释放) */
PVU_API pvu_status_t pvu_session_take_snapshot(pvu_session_t session, pvu_snapshot_t **out_snap);
PVU_API pvu_status_t pvu_snapshot_clone(const pvu_snapshot_t *src, pvu_snapshot_t **out_clone);
PVU_API void         pvu_snapshot_free(pvu_snapshot_t *snap);

/* 零堆分配单子项快速读取 (适合嵌入设备或无堆分配渲染循环) */
PVU_API pvu_status_t pvu_item_read_snapshot(pvu_item_t item,
                                            pvu_item_snapshot_t *out_snap,
                                            char *string_buf,
                                            size_t string_buf_size);

/* -------------------------------------------------------------------------
 * 4. 反向控制接口 (UI -> 引擎/Worker)
 * ------------------------------------------------------------------------- */

PVU_API pvu_status_t pvu_session_pause(pvu_session_t session);
PVU_API pvu_status_t pvu_session_resume(pvu_session_t session);
PVU_API pvu_status_t pvu_session_cancel(pvu_session_t session);
PVU_API bool         pvu_session_is_cancelled(pvu_session_t session);
PVU_API bool         pvu_session_is_paused(pvu_session_t session);

/* 动态限速与采样频率调节 (对标 pv -R 动态修改参数) */
PVU_API pvu_status_t pvu_session_set_rate_limit(pvu_session_t session, double limit_per_sec);
PVU_API pvu_status_t pvu_session_set_emit_interval_ms(pvu_session_t session, uint32_t interval_ms);

/* 辅助工具：若自定义 Worker 需要配合暂停与取消阻塞等待 */
PVU_API pvu_status_t pvu_session_wait_if_paused(pvu_session_t session, int32_t timeout_ms);
PVU_API pvu_status_t pvu_session_throttle_acquire(pvu_session_t session, uint64_t units);

/* -------------------------------------------------------------------------
 * 5. 高级内置适配器 (可选模块：流传输 & 外部进程 FD 监控)
 * ------------------------------------------------------------------------- */

/* 自定义流读写回调 (当不直接传 OS fd 时使用，如 libcurl/加密流/内存流) */
typedef ptrdiff_t (*pvu_stream_read_fn)(void *ctx, void *buf, size_t len, int32_t *out_errno);
typedef ptrdiff_t (*pvu_stream_write_fn)(void *ctx, const void *buf, size_t len, int32_t *out_errno);

typedef struct pvu_transfer_config_s {
    uint32_t            struct_size;
    int                 input_fd;             /* >=0 时直接从 fd 读，否则使用 read_fn */
    int                 output_fd;            /* >=0 时直接向 fd 写，否则使用 write_fn */
    pvu_stream_read_fn  read_fn;
    pvu_stream_write_fn write_fn;
    void               *stream_ctx;

    const char         *label;                /* 展示名称 */
    uint64_t            total_size;           /* 0 表示自动探测 (fstat/SEEK_END) 或未知 */
    bool                size_known;
    size_t              buffer_size;          /* 0 表示自动选择 (默认 400KB~512KB) */
    bool                allow_zero_copy;      /* 允许 copy_file_range / splice */
    bool                track_pipe_fionread;  /* 若 output_fd 是管道，自动扣除未消费字节 */
    bool                stop_at_size;         /* 达到 total_size 后停止 (对标 pv -S) */
    bool                sparse_output;        /* 全零块自动 lseek 留洞 (对标 pv -O) */
    bool                sync_after_write;     /* 每次写入后 fdatasync/fsync */
    bool                discard_output;       /* 仅读取统计不写入 (对标 pv -X) */
    uint32_t            skip_errors_limit;    /* 跳过读错误上限 (对标 pv -E) */
} pvu_transfer_config_t;

PVU_API void         pvu_transfer_config_init(pvu_transfer_config_t *cfg);
PVU_API pvu_status_t pvu_transfer_run(pvu_session_t session, const pvu_transfer_config_t *cfg);

/* 外部进程 FD 监控适配器 (对标 pv -d PID[:FD]) */
typedef struct pvu_watch_target_s {
    int64_t pid;                              /* 目标进程 PID */
    int32_t fd;                               /* 目标 FD；-1 表示自动扫描该进程所有可观测 FD */
} pvu_watch_target_t;

typedef struct pvu_watch_config_s {
    uint32_t                 struct_size;
    const pvu_watch_target_t *targets;
    size_t                   target_count;
    uint32_t                 poll_interval_ms;     /* /proc 或 libproc 扫描周期 (默认 100ms) */
    uint32_t                 closed_linger_ms;     /* FD 关闭后在快照中保留的时间 (默认 1000ms) */
} pvu_watch_config_t;

PVU_API void         pvu_watch_config_init(pvu_watch_config_t *cfg);
PVU_API pvu_status_t pvu_watch_run(pvu_session_t session, const pvu_watch_config_t *cfg);

/* -------------------------------------------------------------------------
 * 6. 可选辅助接口：格式化 & 跨进程 NDJSON Sink
 * ------------------------------------------------------------------------- */

/* 纯函数格式化工具 (线程安全、无全局状态) */
PVU_API size_t pvu_format_bytes(double value, pvu_unit_t unit, char *buf, size_t buf_size);
PVU_API size_t pvu_format_rate(double rate_per_sec, pvu_unit_t unit, char *buf, size_t buf_size);
PVU_API size_t pvu_format_eta(double eta_sec, bool eta_valid, char *buf, size_t buf_size);

/* 跨进程事件导出 Sink (方便 Electron / Python / CLI 桥接) */
PVU_API pvu_status_t pvu_sink_ndjson_attach_fd(pvu_session_t session, int fd, uint64_t *out_listener_id);
PVU_API pvu_status_t pvu_sink_ndjson_attach_socket(pvu_session_t session, const char *unix_socket_path, uint64_t *out_listener_id);

#ifdef __cplusplus
}
#endif

#endif /* PVU_H */
```

---

## 第 6 章：现代 C++17 封装层设计（`include/pvu/pvu.hpp`）

面向 C++ 项目（如 Qt、wxWidgets、Dear ImGui、MFC/WinUI），提供纯头文件 `pvu.hpp`，通过 RAII 自动管理句柄生命周期，支持 `std::function`、`std::string_view` 与 `std::optional`：

```cpp
#pragma once
#include "pvu.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pvu {

class Error : public std::runtime_error {
public:
    explicit Error(pvu_status_t code, const std::string& msg = "")
        : std::runtime_error(msg.empty() ? ("pvu error: " + std::to_string(static_cast<int>(code))) : msg)
        , code_(code) {}
    pvu_status_t code() const noexcept { return code_; }
private:
    pvu_status_t code_;
};

/* 深拷贝快照的 RAII 持有者，可安全跨线程传递 (例如放入 Qt queued event / std::shared_ptr) */
class Snapshot {
public:
    Snapshot() = default;
    explicit Snapshot(const pvu_snapshot_t* raw_to_clone) {
        if (raw_to_clone) {
            pvu_snapshot_t* cloned = nullptr;
            if (pvu_snapshot_clone(raw_to_clone, &cloned) == PVU_OK) {
                ptr_.reset(cloned);
            }
        }
    }
    static Snapshot adopt(pvu_snapshot_t* owned) noexcept {
        Snapshot s;
        s.ptr_.reset(owned);
        return s;
    }

    const pvu_snapshot_t* get() const noexcept { return ptr_.get(); }
    const pvu_snapshot_t* operator->() const noexcept { return ptr_.get(); }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    const pvu_item_snapshot_t& aggregate() const { return ptr_->aggregate; }
    std::vector<pvu_item_snapshot_t> items() const {
        if (!ptr_ || !ptr_->items) return {};
        return {ptr_->items, ptr_->items + ptr_->item_count};
    }

private:
    struct Deleter {
        void operator()(pvu_snapshot_t* p) const noexcept { pvu_snapshot_free(p); }
    };
    std::unique_ptr<pvu_snapshot_t, Deleter> ptr_;
};

class Item {
public:
    explicit Item(pvu_item_t raw = nullptr) noexcept : raw_(raw) {}

    void set_total(uint64_t total, bool size_known = true) { check(pvu_item_set_total(raw_, total, size_known)); }
    void set_current(uint64_t current) { check(pvu_item_set_current(raw_, current)); }
    void advance(uint64_t delta) { check(pvu_item_advance(raw_, delta)); }
    void set_buffered(uint64_t unconsumed) { check(pvu_item_set_buffered(raw_, unconsumed)); }
    void set_label(std::string_view label) {
        std::string tmp(label);
        check(pvu_item_set_label(raw_, tmp.c_str()));
    }
    void finish() { check(pvu_item_finish(raw_)); }
    void fail(pvu_status_t err, int32_t os_errno = 0, std::string_view msg = {}) {
        std::string tmp(msg);
        check(pvu_item_fail(raw_, err, os_errno, tmp.empty() ? nullptr : tmp.c_str()));
    }
    pvu_item_t native_handle() const noexcept { return raw_; }

private:
    static void check(pvu_status_t st) {
        if (st != PVU_OK) throw Error(st);
    }
    pvu_item_t raw_{nullptr};
};

class Session {
public:
    using EventCallback = std::function<void(pvu_event_type_t type, uint64_t item_id, const pvu_snapshot_t& snap)>;

    explicit Session(std::string_view name = "", uint32_t emit_interval_ms = 100) {
        pvu_session_config_t cfg;
        pvu_session_config_init(&cfg);
        std::string name_str(name);
        cfg.session_name = name_str.empty() ? nullptr : name_str.c_str();
        cfg.emit_interval_ms = emit_interval_ms;

        pvu_session_t raw = nullptr;
        auto st = pvu_session_create(&cfg, &raw);
        if (st != PVU_OK) throw Error(st);
        handle_.reset(raw);
    }

    Item add_item(std::string_view label,
                  std::optional<uint64_t> total = std::nullopt,
                  pvu_unit_t unit = PVU_UNIT_BYTES) {
        pvu_item_config_t cfg;
        pvu_item_config_init(&cfg);
        std::string label_str(label);
        cfg.label = label_str.c_str();
        cfg.unit = unit;
        cfg.size_known = total.has_value();
        cfg.total = total.value_or(0);

        pvu_item_t raw_item = nullptr;
        auto st = pvu_session_add_item(handle_.get(), &cfg, &raw_item);
        if (st != PVU_OK) throw Error(st);
        return Item(raw_item);
    }

    uint64_t on_event(EventCallback cb) {
        auto holder = std::make_unique<EventCallback>(std::move(cb));
        uint64_t id = 0;
        auto st = pvu_session_add_listener(
            handle_.get(),
            [](const pvu_event_t* ev, void* ctx) {
                auto* fn = static_cast<EventCallback*>(ctx);
                if (fn && *fn && ev && ev->snapshot) {
                    (*fn)(ev->type, ev->affected_item_id, *ev->snapshot);
                }
            },
            holder.get(),
            &id);
        if (st != PVU_OK) throw Error(st);
        listeners_.emplace_back(id, std::move(holder));
        return id;
    }

    Snapshot take_snapshot() const {
        pvu_snapshot_t* raw = nullptr;
        auto st = pvu_session_take_snapshot(handle_.get(), &raw);
        if (st != PVU_OK) throw Error(st);
        return Snapshot::adopt(raw);
    }

    void pause() { pvu_session_pause(handle_.get()); }
    void resume() { pvu_session_resume(handle_.get()); }
    void cancel() { pvu_session_cancel(handle_.get()); }
    bool is_cancelled() const noexcept { return pvu_session_is_cancelled(handle_.get()); }
    void set_rate_limit(double limit_per_sec) { pvu_session_set_rate_limit(handle_.get(), limit_per_sec); }
    void finish() { pvu_session_finish(handle_.get()); }
    pvu_session_t native_handle() const noexcept { return handle_.get(); }

private:
    struct Deleter {
        void operator()(pvu_session_t s) const noexcept { pvu_session_destroy(s); }
    };
    std::unique_ptr<pvu_session_s, Deleter> handle_;
    std::vector<std::pair<uint64_t, std::unique_ptr<EventCallback>>> listeners_;
};

/* RAII 任务作用域：离开作用域自动标记完成或失败 */
class ScopedTask {
public:
    explicit ScopedTask(Item item) : item_(item) {}
    ~ScopedTask() {
        if (!closed_) {
            try { item_.finish(); } catch (...) {}
        }
    }
    Item& item() noexcept { return item_; }
    void fail(pvu_status_t err, int32_t os_errno = 0, std::string_view msg = {}) {
        closed_ = true;
        item_.fail(err, os_errno, msg);
    }
private:
    Item item_;
    bool closed_{false};
};

} // namespace pvu
```

---

## 第 7 章：核心算法与并发/线程安全设计

### 7.1 单调时钟与暂停时间精确扣除

参考 `pv` 的 `elapsedtime.c` 与 `signal.c` 思路，但彻底移除信号依赖：
- 全程使用单调时钟（Linux/macOS 使用 `clock_gettime(CLOCK_MONOTONIC)` / `std::chrono::steady_clock`，Windows 使用 `QueryPerformanceCounter`），免疫系统校时与 NTP 跳变。
- 维护字段 `start_ns`、`paused_accumulated_ns` 与 `pause_started_ns`：
  $$\text{elapsed\_ns} = (\text{now\_ns} - \text{start\_ns}) - \text{paused\_accumulated\_ns} - \text{current\_pause\_duration\_ns}$$
- 当调用 `pvu_session_pause()` 时，记录 `pause_started_ns = now_ns`；调用 `pvu_session_resume()` 时，将 `(now_ns - pause_started_ns)` 累加到 `paused_accumulated_ns` 并清零 `pause_started_ns`。保证暂停期间 `elapsed_sec` 冻结、平均速率与 ETA 不会因人工暂停而剧烈跌落。

### 7.2 瞬时速率防抖与滑动窗口平均速率

延续 `pv` `calc.c` 的成熟设计并消除边界误差：
1. **瞬时速率防抖**：
   - 当两次采样间隔 $\Delta t = t_{\text{now}} - t_{\text{prev}} \le \text{debounce\_interval\_sec}$（默认 `0.01s`）时，不直接做 $\Delta b / \Delta t$ 除法，而是将增量字节累计到 `pending_bytes`，沿用上一周期瞬时速率 `prev_rate`，防止微秒级回调触发无穷大毛刺。
   - 当 $\Delta t > \text{debounce\_interval\_sec}$ 时，计算：
     $$r_{\text{inst}} = \frac{\Delta b + \text{pending\_bytes}}{\Delta t}$$
     并重置 `pending_bytes = 0`。
2. **环形缓冲滑动窗口平均速率（`avg_rate`）**：
   - 参考 `pv_update_calc_average_rate_history()`，根据 `avg_window_sec` 分配长度为 $L$ 的环形历史数组 `{ elapsed_sec, effective_current }`（窗口小于 20s 步长 1s，否则步长 5s）。
   - 窗口平均速率定义为最新记录点与最老记录点的斜率：
     $$r_{\text{avg}} = \frac{c_{\text{last}} - c_{\text{first}}}{t_{\text{last}} - t_{\text{first}}}$$
   - ETA 计算优先采用 `avg_rate` 而非瞬时速率 `rate`，保证剩余时间预估在网络波动或磁盘缓存刷新时保持平稳可读。

### 7.3 Welford 在线方差算法（替代原生平方和）

`pv-1.12.7` 在 `calc.c` 与 `loop.c` 中通过 `ratesquared_sum / N - mean^2` 计算速率标准差 `mdev`。在高速传输（例如 10 GB/s = $10^{10}$ B/s）下，平方值达到 $10^{20}$ 量级，长期累加极易导致浮点有效数字丢失甚至算出负方差。

`libpvui` 改为采用 **Welford 在线算法**，在每次有效速率测量 $x_n$ 产生时增量更新：

```c
n += 1;
double delta  = x_n - mean;
mean         += delta / (double)n;
double delta2 = x_n - mean;
m2           += delta * delta2;
/* 标准差 stddev = (n > 1) ? sqrt(m2 / (double)n) : 0.0 */
```

该算法无平方溢出风险，内存复杂度 $O(1)$，且始终保证 `m2 >= 0`。

### 7.4 管道滞留字节扣除（`FIONREAD` 补偿）

在流传输适配器 `pvu_transfer_run()` 中，当 `output_fd` 为管道或 FIFO（`S_ISFIFO`）时，写入内核管道缓冲区的数据可能尚未被下游进程读取：
- 每次写入更新前，若平台支持 `ioctl(output_fd, FIONREAD, &pending)`，记录当前管道未消费字节数 `buffered_unconsumed = pending`；
- 暴露给 UI 的有效进度始终为：
  $$\text{current} = \max(0,\; \text{total\_written} - \text{buffered\_unconsumed})$$
- 若检测到 `EOF` 且 `buffered_unconsumed > 0`，适配器使用 `poll(POLLOUT)` 检查读端是否已关闭（`POLLHUP`/`POLLERR`），若读端仍在消费则以轻量周期轮询刷新直至管道排空，避免“进度条提前 100% 但下游仍在慢速处理”的假象。

### 7.5 无信号取消与超时 I/O

为彻底摆脱 `pv` 中 `setitimer(ITIMER_REAL)` + `SIGALRM` 的进程全局侵入设计，`pvu_transfer_run()` 采用如下机制：
1. 在 `pvu_session_t` 内部维护一个跨平台的**唤醒句柄**（Linux 使用 `eventfd`，BSD/macOS 使用自建非阻塞 `pipe()`，Windows 使用 `HANDLE` Event / IOCP）。
2. 所有阻塞读写前，先通过 `poll()` 同时监听目标 `fd` 与唤醒句柄的读事件，超时时间设为 `min(emit_interval_ms, 50ms)`：
   - 若超时返回：立即刷新速率/定时器快照，保证即使上游卡死（0 字节到达），UI 的已用时间、速率衰减与不确定态动画依然持续平滑更新；
   - 若唤醒句柄就绪（`pvu_session_cancel()` 或 `pvu_session_pause()` 被调用）：毫秒级跳出 `poll()` 并响应取消或进入阻塞等待状态，零信号副作用。
3. 对于支持限速（`rate_limit > 0`）的场景，采用基于单调时钟的**令牌桶（Token Bucket）**配合 `5 * rate_limit` 或上限封顶的突发窗口（参考 `pv` `RATE_BURST_WINDOW`），支持运行期通过 `pvu_session_set_rate_limit()` 实时调速。

### 7.6 线程安全与防死锁规范

1. **锁粒度与热路径优化**：
   - 进度更新与控制状态读取使用轻量级互斥锁（或分片锁 + 原子快路径标志 `cancel_requested`、`paused`、`last_emit_ns`）。
   - 当工作线程在 1ms 内高频调用 `pvu_item_advance()` 数万次时，引擎仅更新原子/结构体计数并对比时间戳；未达 `emit_interval_ms` 时**不做任何堆分配、不做浮点数计算、不拷贝快照**，单次调用耗时控制在几十纳秒级。
2. **禁止持锁回调原则（Lock-Free Callback Dispatch）**：
   - 当满足触发条件时，引擎在内部锁保护下构建一份只读快照副本，**释放全部内部锁之后**再依次调用注册的 `pvu_event_cb` 监听器。
   - 因此用户在回调函数内部可以安全地调用 `pvu_session_pause()`、`pvu_session_cancel()`、`pvu_session_set_rate_limit()` 甚至销毁其他对象，不会产生自锁或 AB-BA 死锁。
3. **跨线程监听器安全**：
   - 注销监听器 `pvu_session_remove_listener()` 采用引用计数或回调栅栏等待，确保返回后对应的 `user_data` 可立即安全释放。

---

## 第 8 章：第三方 UI 接入示例

### 8.1 示例一：Qt (C++) — Push 回调 + 跨线程安全更新

利用 `pvu::Snapshot` 对快照进行深拷贝后，通过 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 安全投递至 Qt 主线程更新控件，并通过 UI 按钮实现暂停、恢复与取消控制。

```cpp
#include <QWidget>
#include <QProgressBar>
#include <QLabel>
#include <QPushButton>
#include <QMetaObject>
#include <thread>
#include "pvu/pvu.hpp"

class TransferWidget : public QWidget {
    Q_OBJECT
public:
    TransferWidget(QWidget* parent = nullptr) : QWidget(parent) {
        // 假设已初始化 bar_, statusLabel_, pauseBtn_, cancelBtn_
        session_ = std::make_shared<pvu::Session>("FileCopy", 100 /* 100ms 节流 */);

        session_->on_event([this](pvu_event_type_t type, uint64_t, const pvu_snapshot_t& rawSnap) {
            // 拷贝快照以便跨线程安全传递至 Qt 事件循环
            auto snap = std::make_shared<pvu::Snapshot>(&rawSnap);
            QPointer<TransferWidget> self(this);

            QMetaObject::invokeMethod(this, [self, type, snap]() {
                if (!self) return;
                self->applySnapshot(type, *snap);
            }, Qt::QueuedConnection);
        });

        connect(pauseBtn_, &QPushButton::clicked, this, [this]() {
            if (paused_) { session_->resume(); pauseBtn_->setText("Pause"); }
            else         { session_->pause();  pauseBtn_->setText("Resume"); }
            paused_ = !paused_;
        });
        connect(cancelBtn_, &QPushButton::clicked, this, [this]() {
            session_->cancel();
        });
    }

    void startCopy(int inFd, int outFd, uint64_t totalSize) {
        worker_ = std::jthread([sess = session_, inFd, outFd, totalSize]() {
            pvu_transfer_config_t cfg;
            pvu_transfer_config_init(&cfg);
            cfg.input_fd = inFd;
            cfg.output_fd = outFd;
            cfg.total_size = totalSize;
            cfg.size_known = (totalSize > 0);
            cfg.label = "backup.tar.zst";
            pvu_transfer_run(sess->native_handle(), &cfg);
        });
    }

private:
    void applySnapshot(pvu_event_type_t type, const pvu::Snapshot& snap) {
        const auto& agg = snap.aggregate();
        if (!agg.size_known) {
            bar_->setRange(0, 0); // Qt 原生不确定态动画 (Marquee)
        } else {
            bar_->setRange(0, 1000);
            bar_->setValue(static_cast<int>(agg.percentage * 10.0));
        }

        char rateBuf[64], etaBuf[64];
        pvu_format_rate(agg.avg_rate, agg.unit, rateBuf, sizeof(rateBuf));
        pvu_format_eta(agg.eta_sec, agg.eta_valid, etaBuf, sizeof(etaBuf));
        statusLabel_->setText(QString("%1 | Rate: %2 | ETA: %3")
                                  .arg(QString::fromUtf8(agg.label))
                                  .arg(rateBuf)
                                  .arg(etaBuf));

        if (type == PVU_EVENT_FINISHED) {
            pauseBtn_->setEnabled(false);
            cancelBtn_->setEnabled(false);
        }
    }

    std::shared_ptr<pvu::Session> session_;
    std::jthread worker_;
    bool paused_{false};
    QProgressBar* bar_{nullptr};
    QLabel* statusLabel_{nullptr};
    QPushButton* pauseBtn_{nullptr};
    QPushButton* cancelBtn_{nullptr};
};
```

### 8.2 示例二：Dear ImGui (C++) — Pull 模式每帧主动渲染（支持多 FD 列表）

在游戏工具、音视频编辑器或系统监视器等每帧渲染的 UI 中，无需回调队列，直接每帧 Pull 一份一致快照即可绘制总进度条及全部活跃子项：

```cpp
#include "imgui.h"
#include "pvu/pvu.hpp"

void RenderProgressPanel(pvu::Session& session) {
    pvu::Snapshot snap = session.take_snapshot();
    if (!snap) return;

    const auto& agg = snap.aggregate();
    ImGui::Begin("Task Monitor");

    // 1. 顶部总控制与限速调节
    if (snap->session_state == PVU_STATE_PAUSED) {
        if (ImGui::Button("Resume")) session.resume();
    } else if (snap->session_state == PVU_STATE_RUNNING) {
        if (ImGui::Button("Pause")) session.pause();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) session.cancel();

    static float limitMb = 0.0f;
    if (ImGui::SliderFloat("Rate Limit (MiB/s)", &limitMb, 0.0f, 500.0f)) {
        session.set_rate_limit(static_cast<double>(limitMb) * 1024.0 * 1024.0);
    }

    // 2. 总进度条
    float fraction = agg.size_known ? static_cast<float>(agg.percentage / 100.0) : -1.0f;
    if (agg.size_known) {
        ImGui::ProgressBar(fraction, ImVec2(-1.0f, 0.0f));
    } else {
        // 不确定态动画由 UI 帧时间自驱
        float pulse = 0.5f + 0.5f * sinf(static_cast<float>(ImGui::GetTime()) * 4.0f);
        ImGui::ProgressBar(pulse, ImVec2(-1.0f, 0.0f), "Working...");
    }

    // 3. 多子项明细 (如多文件传输或 watchpid 多 FD)
    ImGui::Separator();
    for (const auto& item : snap.items()) {
        char rateBuf[48], bytesBuf[48];
        pvu_format_bytes(static_cast<double>(item.current), item.unit, bytesBuf, sizeof(bytesBuf));
        pvu_format_rate(item.rate, item.unit, rateBuf, sizeof(rateBuf));

        ImGui::Text("%s (%s, %s)%s", item.label, bytesBuf, rateBuf, item.closed ? " [closed]" : "");
        if (item.size_known) {
            ImGui::ProgressBar(static_cast<float>(item.percentage / 100.0), ImVec2(-1.0f, 14.0f));
        }
    }

    ImGui::End();
}
```

### 8.3 示例三：Electron / Tauri / Python（跨进程 NDJSON 事件流）

通过挂载 `pvu_sink_ndjson_attach_fd()` 或 `pvu_sink_ndjson_attach_socket()`，宿主 CLI 工具只需将状态输出到独立 FD（如 FD 3）或 Unix Domain Socket，即可让任何前端语言零 C 绑定成本直接消费：

```json
{
  "abi": "1.0",
  "seq": 42,
  "event": "progress",
  "timestamp_ns": 18394021123456,
  "session_state": "running",
  "is_final": false,
  "rate_limit": 0.0,
  "aggregate": {
    "item_id": 0,
    "label": "Total",
    "unit": "bytes",
    "current": 524288000,
    "total": 1073741824,
    "size_known": true,
    "percentage": 48.83,
    "elapsed_sec": 12.40,
    "eta_sec": 13.02,
    "eta_valid": true,
    "rate": 42152300.5,
    "avg_rate": 42281290.3
  },
  "items": [
    {
      "item_id": 1,
      "label": "pid:12480 fd:4",
      "resource_path": "/mnt/nas/backup.tar.gz",
      "state": "running",
      "unit": "bytes",
      "current": 524288000,
      "total": 1073741824,
      "buffered_unconsumed": 0,
      "size_known": true,
      "percentage": 48.83,
      "rate": 42152300.5,
      "avg_rate": 42281290.3,
      "os_pid": 12480,
      "os_fd": 4,
      "closed": false
    }
  ]
}
```

---

## 第 9 章：推荐项目目录结构、构建与测试验证方案

### 9.1 推荐目录结构（CMake 工程）

```text
libpvui/
├── CMakeLists.txt
├── LICENSE                        # MIT / Apache-2.0
├── cmake/
│   └── pvuiConfig.cmake.in        # find_package(pvui CONFIG) 支持
├── pkgconfig/
│   └── pvui.pc.in                 # pkg-config 支持
├── include/
│   └── pvu/
│       ├── pvu.h                  # 核心 C99 公共头文件
│       └── pvu.hpp                # C++17 Header-Only RAII 封装
├── src/
│   ├── core/
│   │   ├── session.c              # Session / Item 管理与快照构建
│   │   ├── calc.c                 # 防抖速率、环形窗口均值、Welford 方差、ETA
│   │   ├── clock.c                # 跨平台单调时钟与暂停计时
│   │   ├── wakeup.c               # 跨平台无信号唤醒句柄 (eventfd/pipe/Event)
│   │   └── format.c               # 纯函数式字节/速率/ETA 格式化
│   ├── adapters/
│   │   ├── transfer.c             # 可选流传输引擎 (零拷贝/限速/稀疏/FIONREAD)
│   │   ├── watch_linux.c          # Linux /proc/<pid>/fdinfo 监控
│   │   ├── watch_macos.c          # macOS libproc 监控
│   │   └── watch_stub.c           # 其他平台降级实现
│   └── sinks/
│       └── ndjson_sink.c          # NDJSON 序列化与 Socket/FD 输出 Sink
├── examples/
│   ├── c_basic_progress.c
│   ├── cpp_imgui_demo.cpp
│   └── qt_transfer_widget/
└── tests/
    ├── test_calc_welford.c        # 算法与数值稳定性单测
    ├── test_pause_resume.c        # 暂停计时与恢复一致性测试
    ├── test_concurrency_tsan.cpp  # 多生产者 + 多消费者并发压测
    ├── test_transfer_backpressure.c # 管道 FIONREAD 与零拷贝边界测试
    └── test_cancel_latency.c      # 阻塞读写毫秒级无信号取消验证
```

### 9.2 构建与集成特性

* **产物灵活**：支持通过 CMake 选项 `-DPVU_BUILD_SHARED=ON/OFF`、`-DPVU_ENABLE_ADAPTERS=ON/OFF`（纯算法引擎可零系统特化编译）、`-DPVU_ENABLE_NDJSON=ON/OFF` 裁剪体积。
* **标准包导出**：安装导出 `pvui::pvui`（C 目标）与 `pvui::pvui_cpp`（接口头文件目标），以及 `pvui.pc`。

### 9.3 验证与质量保障矩阵

| 验证维度 | 重点测试场景 | 验收标准 |
| :--- | :--- | :--- |
| **算法正确性与数值稳定性** | 零字节传输、超大总量（>4GiB `uint64_t`）、高速率（10+ GB/s）下 Welford 标准差计算 | 无 `int32`/`off_t` 溢出；方差永不为负且与离线精确结果误差 $< 10^{-6}$ |
| **未知总量语义** | `size_known = false` 时推进数据并查询快照 | 始终保持 `size_known == false`、`percentage == -1.0`、`eta_valid == false` |
| **暂停/恢复精度** | 运行 200ms -> 暂停 500ms -> 恢复运行 200ms | `elapsed_sec` 仅包含 ~0.4s，速率不因暂停发生 50% 以上的虚低跳水 |
| **并发与防死锁** | 8 线程高频 `advance` + 2 线程循环 `take_snapshot` + 回调内反向调用 `pause/set_rate_limit` | ThreadSanitizer (TSan) & AddressSanitizer (ASan) 零报错、零死锁 |
| **取消响应延迟** | `input_fd` 处于阻塞读管道（无数据到达）时调用 `pvu_session_cancel()` | 50ms 内安全退出 `pvu_transfer_run()`，返回 `PVU_ERR_CANCELLED` |
| **管道背压补偿** | 模拟慢速下游消费者读取管道 | `current` 随下游消费进度真实推进，不因内核管道缓存造成提前 100% 假象 |
