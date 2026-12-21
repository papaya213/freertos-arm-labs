# Lab 02 — Task Scheduling Tracer

> 实验日期：2026-12-19  
> 状态：已在 Raspberry Pi 2B V1.1 实机验证通过，捕获 128 条调度记录。

## 1. 实验目标

在 [Lab 01](01-cross-compilation.md) 已建立的 FreeRTOS 裸机运行环境中，实现一个类似 Linux `perf sched` / ftrace `sched_switch` 的轻量级调度追踪器。

目标不是简单地增加一个 Task List 刷新频率，而是：

- 观察 Task 之间真实的调度切换顺序。
- 获取微秒级时间戳，分析任务运行区间和抢占。
- 通过实际数据解释为何现有 Task List 中高优先级任务经常显示 Blocked。
- 为后续 per-task profiling、调度延迟及 Cortex-A7 PMU 实验建立基础。

## 2. Baseline：理解原有 Demo

现有工程使用单核 FreeRTOS，tick rate 为 1000 Hz（1 ms）。

| Task ID（本次启动） | Task | Priority | 函数 | 循环延迟 | 职责 |
|---:|---|---:|---|---:|---|
| 1 | HARE | 4 | `task1()` | 10 ms | 红色进度条 |
| 2 | TURTLE | 4 | `task2()` | 35 ms | 蓝色进度条 |
| 3 | TIMER | 3 | `task3()` | 1000 ms | CPU Usage 输出、LED |
| 4 | DETAIL | 2 | `task4()` | 10000 ms | Task List 输出 |
| 5 | IDLE | 0 | 内核创建 | — | Idle Task |

延迟来自 Demo 中的 `vTaskDelay()`，是以 tick 为单位的相对延迟，并不代表严格固定的任务周期。TIMER 是应用创建的任务，不是 FreeRTOS 的 Software Timer Service Task。

多个应用 Task 通过 `barSemaphore`（Binary Semaphore）串行访问屏幕输出。DETAIL 调用 `vTaskList()` 时也持有该 Semaphore。

### 2.1 Task List 的含义

| 列 | 含义 |
|---|---|
| Task | 任务名称 |
| State | X：Running（当前移植的显示），R：Ready，B：Blocked，另可能有 S/D |
| Prio | 当前优先级，数字越大优先级越高 |
| Stack | Stack High Water Mark，任务生命周期中观察到的最小剩余栈 |
| Num | 内核分配的 TCB 编号，用于区分任务 |

例如 HARE 创建时分配 2048 words 的栈，在 32 位 Port 中为 8192 B。如果 Stack 列显示 1982，则历史最小剩余约 7928 B，估计峰值消耗为 264 B。该值来自栈水位检查，不是瞬时 Stack Pointer 或严格的栈占用测量。固定工作负载会让水位很快稳定。

Num 对应 `uxTCBNumber`，不是运行次数或切换次数；不要与应用可设置的 `uxTaskNumber` 字段混淆。

### 2.2 为什么 DETAIL 总显示 Running？

DETAIL 本身是采样者：它获得 CPU 后调用 `vTaskList()`，打印当前快照，再延迟 10 秒。高于它优先级的 Task 通常需要先进入 Blocked 状态，DETAIL 才有运行机会。屏幕保存的是这一次快照，因此高优先级任务可能长期显示 B，即使它们实际上频繁运行。

即使将 DETAIL 的刷新间隔缩短，也不能完全消除这一由监控任务优先级造成的采样偏差。事件追踪能捕获快照之间发生的切换。

## 3. Tracer V1.0 设计

```mermaid
flowchart TD
    A["vTaskSwitchContext()"] --> B["Select Next Task / Update pxCurrentTCB"]
    B --> C["traceTASK_SWITCHED_IN()"]
    C --> D["Read BCM2836 System Timer CLO"]
    C --> E["Read TCB Number"]
    D --> F["Fixed Trace Buffer (RAM)"]
    E --> F
    F --> G{"128 records captured?"}
    G -->|No| H["Continue tracing"]
    G -->|Yes| I["Freeze capture"]
    I --> J["DETAIL Task: TraceDump()"]
    J --> K["HDMI output: first 16 transitions"]
```

设计选择：

- 仅使用 `traceTASK_SWITCHED_IN()`，无需修改内核 `tasks.c`。
- 只记录时间戳与下一个被选中的 Task ID。
- 跳过重复选中同一个 Task 的事件。
- 使用固定容量 128 条（1 KiB）缓冲区，填满后停止采集。
- 不在 Scheduler Hook 中进行打印、内存动态分配、阻塞等待或调用调度 API。
- DETAIL 在普通任务上下文中批量打印，并复用现有屏幕 Semaphore。

V1.0 为一次性启动 Trace，不是持续采样的 Ring Buffer。

### 3.1 时间基准

| Timestamp 来源 | 分辨率 | 用途 |
|---|---|---|
| FreeRTOS Tick | 1 ms | 粗粒度调度观察 |
| BCM2836 System Timer | 1 μs | 本实验的时间戳 |
| Cortex-A7 PMU Cycle Counter | CPU cycle（取决于配置） | 后续精细分析 |

Pi 2B V1.1 的 ARM 侧 System Timer base 为 `0x3F003000`，读取低 32 位计数器 `CLO`（offset `0x04`），故寄存器地址为 `0x3F003004`。只读这个已运行的计数器，不修改硬件 Timer 配置。

低 32 位计数器约每 4294.967 秒回绕一次，短时间窗口可以用无符号减法处理跨回绕的间隔。该地址针对 BCM2836 / 本实验使用的外设映射，不应直接用于其他 SoC。

## 4. 实现步骤

以下路径相对于仓库中的 `FreeRTOSv10.1.1/`。已存在 Lab 02 源码的情况下无需再次插入同名函数。

### 4.1 检查 FreeRTOS Trace Hook

```bash
grep -nE 'traceTASK_SWITCHED_IN|traceTASK_SWITCHED_OUT|uxTCBNumber' FreeRTOS/Source/tasks.c
grep -nE 'configUSE_TRACE_FACILITY|traceTASK_SWITCHED_IN' Demo/FreeRTOSConfig.h
```

```mermaid
flowchart TD
    A["Save task context (Port)"] --> B["vTaskSwitchContext()"]
    B --> C["traceTASK_SWITCHED_OUT()"]
    C --> D["Select Ready Task"]
    D --> E["Update pxCurrentTCB"]
    E --> F["traceTASK_SWITCHED_IN()"]
    F --> G["Restore selected task context (Port)"]
```

示意图描述一般切换路径，省略调度器挂起等分支。Hook 在任务已被选中、但其上下文尚未完全恢复的阶段执行，因此时间戳不等同于执行第一条任务指令的精确时间。

### 4.2 修改 `Demo/FreeRTOSConfig.h`

确保 `configUSE_TRACE_FACILITY` 为 1（原 Demo 已使用 `vTaskList()`）。在头文件 include guard 最后一个 `#endif` 之前加入：

```c
#ifndef __ASSEMBLER__

extern void vSchedTraceIn(unsigned int task_id);

#define traceTASK_SWITCHED_IN() \
    vSchedTraceIn((unsigned int)pxCurrentTCB->uxTCBNumber)

#endif
```

若配置文件已定义同名 Hook，应合并其功能而不是重复定义。这里的 `pxCurrentTCB` 是内核内部变量，经宏展开在 `tasks.c` 中访问。

### 4.3 在 `Demo/main.c` 中实现采集

在 include 部分后、各 Task 函数前加入：

```c
#define TRACE_CAPACITY 128U

#define SYSTEM_TIMER_CLO \
    (*(volatile uint32_t *)0x3F003004U)

typedef struct {
    uint32_t timestamp_us;
    uint32_t task_id;
} TraceEvent;

static TraceEvent trace_buffer[TRACE_CAPACITY];
static volatile unsigned int trace_count = 0;

void vSchedTraceIn(unsigned int task_id)
{
    unsigned int index = trace_count;

    /* Stop recording when the buffer is full. */
    if (index >= TRACE_CAPACITY)
        return;

    /* Ignore repeated selection of the same task. */
    if (index > 0 &&
        trace_buffer[index - 1].task_id == task_id)
        return;

    trace_buffer[index].timestamp_us = SYSTEM_TIMER_CLO;
    trace_buffer[index].task_id = task_id;

    /* Publish the event after writing its contents. */
    __asm__ volatile("" ::: "memory");
    trace_count = index + 1;
}
```

每个 event 占 8 B。对于相邻记录，上一条的 task_id 为 Previous Task，当前条为 Next Task。第一条记录仅用于建立时间窗口起点。

### 4.4 实现 Trace Dump

在 `main.c` 中加入：

```c
static void TraceDump(void)
{
    static int dumped = 0;

    if (dumped || trace_count < TRACE_CAPACITY)
        return;

    __asm__ volatile("" ::: "memory");

    GotoXY(0, 24);
    printf("Scheduler Trace: %u events\n", trace_count);

    uint32_t base = trace_buffer[0].timestamp_us;

    for (unsigned int i = 1; i < 17; i++) {
        uint32_t elapsed =
            trace_buffer[i].timestamp_us - base;

        printf("%u us: Task %u -> Task %u\n",
               (unsigned int)elapsed,
               (unsigned int)trace_buffer[i - 1].task_id,
               (unsigned int)trace_buffer[i].task_id);
    }

    dumped = 1;
}
```

在 `task4()` 中，打印 Task List 后、释放 `barSemaphore` 之前执行：

```c
TraceDump();
```

这样采集满 128 条记录后，显示前 16 次切换，且只打印一次。V1.0 依赖单核、调度 Hook 不嵌套写入且缓冲区冻结后再读取的条件；这里的 compiler barrier 和 volatile 不是 SMP 同步机制。

### 4.5 编译、部署及验证

```bash
make clean && make Pi2
```

与 Lab 01 一样，仅替换 SD 卡上当前使用的 `kernel7.img`。上电后等待 DETAIL 完成下一次刷新（默认约 10 秒）。

验收标准：进度条和 Task List 仍然正常显示，并且出现 `Scheduler Trace: 128 events` 及一系列带微秒时间戳的 Task Switch 记录。

## 5. 实机结果

2026-12-19，Pi 2B V1.1 实验截图确认 Tracer 正常运行。屏幕上的运行信息包括：

- SmartStart v2.12；ARM7 AARCH32；CPU part 0xC07（Cortex-A7）。
- 检测到 4 个核心；当前 FreeRTOS 仍为单核调度。
- CPU frequency 显示 900000000 Hz；tick rate 为 1000 Hz。
- CPU usage 显示 13%。
- `Scheduler Trace: 128 events`。

以下为从真实 HDMI 照片转录的前 16 次切换，而非模拟数据。时间戳相对于第一条缓冲区记录（该记录表示 Task 2 已被选中，并作为 0 μs 的窗口起点）。

```csv
timestamp_us,prev_task,next_task
1039,2,1
1063,1,2
1810,2,1
3524,1,3
5525,3,4
13055,4,1
13077,1,4
18703,4,1
20419,1,4
20432,4,5
30072,5,1
31690,1,5
36077,5,2
37828,2,5
41083,5,1
42795,1,5
```

实际采集了 128 条记录，照片仅覆盖前 16 个切换事件；剩余事件未从设备导出，以下统计不包含它们。

### 5.1 计算各 Task 的累计运行区间

从相邻时间戳之差，累计到该区间内被选中的 Task。

```text
interval[i] = timestamp[i + 1] - timestamp[i]
runtime[task_id[i]] += interval[i]
share = runtime / observation_window
```

采集窗口总长为 42,795 μs（42.795 ms）。

| Task | 完整区间数 | 累计时间 (μs) | 窗口占比 |
|---|---:|---:|---:|
| HARE (1) | 6 | 6,806 | 15.90% |
| TURTLE (2) | 3 | 3,537 | 8.26% |
| TIMER (3) | 1 | 2,001 | 4.68% |
| DETAIL (4) | 3 | 13,169 | 30.77% |
| IDLE (5) | 3 | 17,282 | 40.38% |
| **Total** | **16** | **42,795** | **100%（四舍五入）** |

窗口内非 IDLE 的时间占比约为 59.62%，但不等于屏幕上的 13% CPU usage：这是很短的启动阶段窗口，包含初次打印和初始化后的调度行为，统计口径与 Demo 的 CPU usage 也不一定相同。

以上为调度选中区间的 wall-clock 时间，不是精确的独占执行时间；其间可能包含中断、调度及 Hook 本身的开销。

### 5.2 HARE 正常执行时间与异常短区间

| 执行区间 (μs) | 长度 (μs) |
|---|---:|
| 1810–3524 | 1714 |
| 18703–20419 | 1716 |
| 30072–31690 | 1618 |
| 41083–42795 | 1712 |

这些完整运行区间在约 1.6–1.7 ms，基本一致。

但整个窗口中还出现了两次很短的 HARE 执行区间：启动初期的 24 μs，以及以下片段中的 22 μs：

```text
13055 us: DETAIL -> HARE
13077 us: HARE   -> DETAIL    (22 us)
18703 us: DETAIL -> HARE
20419 us: HARE   -> DETAIL   (1716 us)
20432 us: DETAIL -> IDLE
```

### 5.3 共享资源竞争假设

结合 Demo 源码，更合理的解释是：HARE 被唤醒并抢占 DETAIL，但尝试获取 DETAIL 持有的 `barSemaphore` 时进入 Blocked，调度器重新选择 DETAIL。约 5.626 ms 后，DETAIL 可能释放 Semaphore，使 HARE 重新 Ready 并抢占；随后 HARE 运行正常的工作路径。

```mermaid
sequenceDiagram
    participant D as DETAIL (Priority 2)
    participant S as barSemaphore
    participant H as HARE (Priority 4)
    D->>S: Take semaphore
    Note over D: Print task list
    Note over H: Delay expires
    H->>S: Attempt take after preemption
    S-->>H: Unavailable
    Note over H: Blocked
    Note over D: Resume execution
    D->>S: Give semaphore
    Note over H: Ready and selected again
    H->>S: Acquire semaphore
    Note over H: Draw progress bar
    H->>S: Give semaphore
    Note over H: vTaskDelay()
    Note over D: Resume execution
```

**证据边界：** Trace 直接证明 Task 切换发生及相邻事件间隔；Semaphore 的上述状态与动作是依据源码和时间序列提出的待验证假设，而不是当前 Trace 直接记录的事件。22 μs 不代表 Context Switch overhead，5.626 ms 也不能直接认定为精确的 Semaphore 等待时间。

下一步增加 Take/Give、阻塞/唤醒事件才能区分这一假设与其他调度原因。Binary Semaphore 本身不提供 Mutex 的 priority inheritance；是否出现典型的 Priority Inversion，还需要额外的中间优先级任务或相应 Trace 证据。

## 6. 结论

1. Task List 只是带采样偏差的状态快照，而调度事件记录能够显示短时间内发生的执行区间与任务抢占。
2. Tracer V1.0 成功运行，并可通过相邻时间戳得到粗粒度的 per-task runtime 分布。
3. 实际 Trace 显示在正常的毫秒级 HARE 工作区间之外，还存在几十微秒的短执行区间，提示共享资源竞争值得进一步测量。
4. 当前实验仅捕获 Task Selection 事件，不直接测量 Context Switch 本身的指令级开销，也不单独区分 ISR 时间。

## 7. 后续实验

| Lab | 内容 |
|---|---|
| 2.1 | 自动累计 per-task runtime、调度次数和 CPU utilization |
| 2.2 | 记录 Semaphore Take/Give 与阻塞事件，验证竞争假设 |
| 2.3 | Binary Semaphore vs Mutex：Priority Inheritance 对比 |
| 3 | 初始化 Cortex-A7 PMUv2，读取 Cycle Counter 和指令计数 |
| 4 | Cache / MMU / Memory access 性能实验 |

## References

- [Upstream demo main.c](https://github.com/LdB-ECM/Raspberry-Pi/blob/master/FreeRTOSv10.1.1/Demo/main.c)
- [FreeRTOS: Trace Hook Macros](https://www.freertos.org/Documentation/02-Kernel/02-Kernel-features/09-RTOS-trace-feature)
- [FreeRTOS: uxTaskGetStackHighWaterMark](https://www.freertos.org/Documentation/02-Kernel/04-API-references/03-Task-utilities/04-uxTaskGetStackHighWaterMark)
- [FreeRTOS community: TaskNumber vs TCBNumber](https://forums.freertos.org/t/tasknumber-vs-tcbnumber/15241)
- [BCM2835 ARM Peripherals, Chapter 12: System Timer](https://www.raspberrypi.com/app/uploads/2012/02/BCM2835-ARM-Peripherals.pdf)
- [Raspberry Pi processor information](https://www.raspberrypi.com/documentation/computers/processors.html)
- [ARM Cortex-A7 MPCore Technical Reference Manual](https://developer.arm.com/documentation/ddi0464/latest/)
