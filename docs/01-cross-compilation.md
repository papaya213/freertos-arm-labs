# Lab 01 — Cross Compilation and Bare-Metal Boot

> 实验日期：2026-12-19  
> 状态：已在 Raspberry Pi 2 Model B V1.1 实机验证通过。

## 1. 实验目标

在不依赖 Linux 运行环境的情况下，建立 Raspberry Pi 上的 FreeRTOS 交叉编译、部署和验证流程。

本实验使用已有的 FreeRTOS 10.1.1 裸机移植，而非从零实现 BSP。通过修改 Demo 的一行启动信息，验证生成的镜像确实来自本地编译，而不是仓库中提供的预编译镜像。

**验收标准：** 自行编译的镜像可以启动，HDMI 上显示新的标识字符串，原有 HARE / TURTLE 任务仍可运行。

## 2. 实验环境

| 项目 | 配置 |
|---|---|
| Target board | Raspberry Pi 2 Model B, PCB V1.1 |
| SoC | Broadcom BCM2836 |
| CPU | Quad-core ARM Cortex-A7, ARMv7-A |
| Execution mode | AArch32 |
| CPU frequency | Demo 报告 900 MHz |
| RTOS | FreeRTOS 10.1.1（社区移植） |
| Scheduler | Single-core FreeRTOS，虽然硬件有 4 个核心 |
| System tick | 1000 Hz（1 ms） |
| Build host | Windows 11 + WSL Ubuntu 22.04 |
| Toolchain | GNU Arm Embedded Toolchain（`arm-none-eabi`） |
| Boot medium | microSD，FAT32 启动分区 |
| Output | HDMI framebuffer |

上游项目：[LdB-ECM/Raspberry-Pi — FreeRTOSv10.1.1](https://github.com/LdB-ECM/Raspberry-Pi/tree/master/FreeRTOSv10.1.1)。

说明：本次记录未包含实际 GCC 版本号、原始镜像哈希和 Git commit hash 的历史输出，复现实验时应记录它们，不将假定值当作实测数据。

## 3. 项目结构

在仓库根目录下，实验源码位于：

```text
freertos-arm-labs/
├── LICENSE
├── README.md
├── .gitignore
├── FreeRTOSv10.1.1/
│   ├── Demo/
│   │   ├── main.c
│   │   ├── FreeRTOSConfig.h
│   │   ├── emb-stdio.c
│   │   ├── emb-stdio.h
│   │   └── Makerules
│   ├── FreeRTOS/Source/
│   ├── loader/RaspberryPi/
│   ├── DiskImg/
│   ├── build/
│   ├── Makefile
│   ├── rpi32.ld
│   └── rpi64.ld
└── docs/
    ├── 01-cross-compilation.md
    └── 02-task-scheduling-tracer.md
```

| 目录或文件 | 职责 |
|---|---|
| `Demo/main.c` | 应用入口和 Demo Task |
| `Demo/FreeRTOSConfig.h` | 内核配置 |
| `FreeRTOS/Source/` | FreeRTOS Kernel 和架构相关 Port |
| `loader/RaspberryPi/` | SmartStart、启动代码及硬件访问 |
| `rpi32.ld` | ARM32 链接脚本 |
| `DiskImg/` | 预编译或本地生成的启动镜像，以及启动相关文件 |

## 4. Boot Flow

本实验不安装 Raspberry Pi OS，也不需要 Linux root filesystem。Pi 2 的 Boot Firmware 从 SD 卡加载 ARM 裸机镜像。

```mermaid
flowchart TD
    A["SoC Boot ROM (VideoCore)"] --> B["bootcode.bin"]
    B --> C["start.elf + fixup.dat"]
    D["config.txt"] --> C
    C --> E["Load kernel7.img into RAM"]
    E --> F["ARM Startup Assembly / SmartStart"]
    F --> G["BSP Initialization"]
    G --> H["main()"]
    H --> I["Create FreeRTOS Tasks"]
    I --> J["vTaskStartScheduler()"]
    J --> K["HARE / TURTLE / TIMER / DETAIL / IDLE"]
```

此图为启动流程简化示意。具体镜像加载地址和入口应以项目的启动配置、链接脚本和 ELF 为准，而非假设所有 Pi 镜像都使用相同地址。

## 5. 实验步骤

### 5.1 备份工作正常的启动镜像

先用项目 `DiskImg/` 中的预编译镜像验证板卡、SD 卡和显示器工作正常。

将 SD 卡中全部启动文件备份到电脑。特别要保留原始 `kernel7.img`、`config.txt` 和匹配的 Firmware。

已有可启动的 SD 卡无需重新格式化。本实验仅替换目标 kernel 镜像。

### 5.2 安装 GNU ARM 交叉编译工具链

在 WSL Ubuntu 中执行：

```bash
sudo apt update
sudo apt install -y git make gcc-arm-none-eabi binutils-arm-none-eabi libnewlib-arm-none-eabi
```

验证环境：

```bash
arm-none-eabi-gcc --version
arm-none-eabi-gcc -dumpmachine
make --version
```

`-dumpmachine` 的目标应为 `arm-none-eabi`。这里使用裸机 EABI 工具链，而非面向 Linux 进程的 `arm-linux-gnueabihf`。

### 5.3 获取源码

若尚未获取上游项目：

```bash
mkdir -p ~/raspi
cd ~/raspi
git clone https://github.com/LdB-ECM/Raspberry-Pi.git
cd Raspberry-Pi/FreeRTOSv10.1.1
```

若使用本实验仓库，则从仓库根目录进入：

```bash
cd FreeRTOSv10.1.1
```

建议记录版本：

```bash
git rev-parse HEAD
git status --short
```

### 5.4 首次编译

上游 Makefile 的 Linux 分支默认使用 `arm-none-eabi` 工具链，Pi 2 的构建目标为 `Pi2`（区分大小写）。

```bash
mkdir -p build
make clean
make Pi2
```

Pi 2 构建使用的代表性选项包括：

| 参数 | 作用 |
|---|---|
| `-mcpu=cortex-a7` | Cortex-A7 目标处理器 |
| `-ffreestanding` | 裸机执行环境 |
| `-nostartfiles` | 不使用工具链默认 startup files |
| `-O3` | 优化级别 |
| `rpi32.ld` | 链接脚本 |

构建成功后检查：

```bash
file freertos.elf
arm-none-eabi-size freertos.elf
ls -lh DiskImg/kernel7.img
```

### 5.5 修改启动输出

在 `Demo/main.c` 的 `main()` 中，将原有输出修改为：

```diff
- printf("Task tick rate: %u\n", configTICK_RATE_HZ);
+ printf("MY BUILD V1 - Task tick rate: %u\n", configTICK_RATE_HZ);
```

只改变标识字符串，不修改 tick rate 或调度器逻辑。

```bash
git diff -- Demo/main.c
make clean && make Pi2
strings DiskImg/kernel7.img | grep 'MY BUILD V1'
```

成功后应能在新镜像中查找到标识字符串。注意：仓库自带的预编译镜像可能仍留在 `DiskImg/`，因此必须确保构建成功，不能仅凭镜像文件存在判断编译通过。

### 5.6 部署与验证

从当前项目目录打开 Windows Explorer：

```bash
(cd DiskImg && explorer.exe .)
```

1. 确认 SD 卡中 `config.txt` 选择的 ARM32 镜像为 `kernel7.img`。
2. 将本地新生成的 `kernel7.img` 复制到 SD 卡的启动分区，覆盖对应文件。
3. 保持原有 boot firmware 和启动配置不变。
4. 安全弹出 SD 卡，断电后插入 Pi，再上电。
5. 观察 HDMI 输出及进度条是否正常刷新。

本实验的实际结果：用户确认启动成功，并看到修改后的字符串。

## 6. ELF 与 Raw Binary Image

`kernel7.img` 并不是磁盘镜像或文件系统镜像。在本工程中，它是从已链接的 ELF 生成的原始 ARM32 裸机二进制。

```mermaid
flowchart LR
    S["C / Assembly Source"] --> C["arm-none-eabi-gcc"]
    C --> O["Object Files (.o)"]
    O --> L["Link with rpi32.ld"]
    L --> E["freertos.elf"]
    E --> B["objcopy -O binary"]
    B --> I["DiskImg/kernel7.img"]
    E --> A["Map / Disassembly / Debug"]
    I --> T["SD Card / Boot"]
```

实际 Makefile 使用：

```bash
arm-none-eabi-objcopy freertos.elf -O binary DiskImg/kernel7.img
```

| 内容 | ELF | Raw binary |
|---|---|---|
| 机器指令、已初始化数据 | 有 | 有 |
| ELF Header / Entry Point | 有 | 无 |
| Section / Symbol Table | 有 | 无 |
| Debug 信息 | 可能有 | 无 |
| 用途 | 分析和调试 | 裸机启动 |

`objcopy -O binary` 按被复制 section 的加载地址生成连续的原始字节数据，并丢弃符号和重定位信息。通常 `.bss` 不需要把全部零值存入镜像，而由 startup code 负责初始化。具体 section 布局可通过 ELF 检查。

`kernel7.img` 中的 `7` 是 Raspberry Pi 对 ARM32 镜像的命名约定，不是 FreeRTOS 版本号。

### 6.1 分析命令

```bash
file freertos.elf DiskImg/kernel7.img
arm-none-eabi-readelf -h freertos.elf
arm-none-eabi-readelf -l freertos.elf
arm-none-eabi-objdump -h freertos.elf
arm-none-eabi-nm -n freertos.elf
arm-none-eabi-objdump -d freertos.elf
```

也可以直接反汇编 RAW 文件：

```bash
arm-none-eabi-objdump -D -b binary -m arm DiskImg/kernel7.img
```

RAW 文件没有符号和 section 信息，所以该方法可能把数据误解释为指令，地址也需要根据实际加载地址解释。日常分析建议优先使用 ELF。

## 7. 验收结果与常见问题

- [x] 上游预编译镜像可以在 Pi 2B V1.1 启动。
- [x] 在 WSL 中成功配置 ARM32 交叉编译环境。
- [x] 使用 `make Pi2` 完成本地构建。
- [x] 通过 SD 卡部署本地镜像。
- [x] 在 HDMI 界面观察到修改后的标识字符串。

若后续遇到构建失败，首先检查 `arm-none-eabi-gcc` 是否在 PATH 中、Makefile 的目标是否为 `Pi2`，以及是否使用完整 clean build。若启动失败，恢复原始镜像即可重新验证 baseline；不要同时改变 Firmware 和 Linker Script。

## 8. Next Lab

[Lab 02 — Task Scheduling Tracer](02-task-scheduling-tracer.md)：在现有 Demo 上实现低开销的调度事件采集，分析 Task 状态、抢占、运行时间和共享资源竞争。

## References

- [LdB-ECM/Raspberry-Pi: FreeRTOSv10.1.1](https://github.com/LdB-ECM/Raspberry-Pi/tree/master/FreeRTOSv10.1.1)
- [Project Makefile](https://github.com/LdB-ECM/Raspberry-Pi/blob/master/FreeRTOSv10.1.1/Makefile)
- [Demo main.c](https://github.com/LdB-ECM/Raspberry-Pi/blob/master/FreeRTOSv10.1.1/Demo/main.c)
- [Raspberry Pi documentation: Configuration](https://www.raspberrypi.com/documentation/computers/configuration.html)
- [GNU Binutils: objcopy](https://www.sourceware.org/binutils/docs/binutils/objcopy.html)
