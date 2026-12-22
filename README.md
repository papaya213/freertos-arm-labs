# FreeRTOS ARM Labs

Hands-on experiments in bare-metal ARM systems, real-time scheduling, and performance analysis on the Raspberry Pi 2 Model B.

The goal is to understand the interaction between the FreeRTOS kernel, the ARM processor, and the underlying hardware through reproducible experiments and measurements. The project starts with an existing FreeRTOS port rather than implementing an RTOS from scratch.

## Target platform

| Component | Configuration |
| --- | --- |
| Board | Raspberry Pi 2 Model B, PCB V1.1 |
| SoC | Broadcom BCM2836 |
| CPU | Quad-core ARM Cortex-A7 (ARMv7-A), 900 MHz |
| Execution mode | AArch32, bare metal |
| RTOS | FreeRTOS 10.1.1, community Raspberry Pi port |
| Scheduler | Single-core, 1 kHz tick |
| Build environment | WSL2 / Ubuntu 22.04, GNU Arm Embedded Toolchain |
| Boot and output | microSD card, HDMI framebuffer |

The current port uses one core for FreeRTOS scheduling despite the four-core hardware. Neither Linux on the target nor network connectivity is required for the current labs.

## Experiments

| Lab | Topics | Status |
| --- | --- | --- |
| [01 — Cross Compilation and Bare-Metal Boot](docs/01-cross-compilation.md) | ARM cross-toolchain, startup flow, ELF, linker script, raw boot image | Verified on hardware |
| [02 — Task Scheduling Tracer](docs/02-task-scheduling-tracer.md) | Scheduler hooks, task state, microsecond timestamps, runtime intervals, preemption | Verified on hardware |

The lab notes contain implementation details, experimental observations, and limitations (currently written in Chinese).

### Highlights

- Built and booted a locally modified FreeRTOS image on physical hardware, independently of the upstream prebuilt demo.
- Implemented an event-based scheduler tracer using `traceTASK_SWITCHED_IN()`, without modifying the kernel's scheduling algorithm.
- Used the BCM2836 System Timer for timestamps with 1 µs resolution.
- Captured 128 task-selection records in a fixed 1 KiB buffer, including transitions between application tasks and IDLE.
- Analyzed 16 observed transitions spanning approximately 42.8 ms, including short execution intervals that suggest shared-resource contention.

The tracer measures intervals between task selection events, not exclusive task execution time or isolated context-switch latency. ISR time and scheduler overhead are not separated by the current implementation.

## Quick start

### 1. Install the cross-compilation toolchain

On Ubuntu or WSL:

```bash
sudo apt update
sudo apt install -y git make gcc-arm-none-eabi binutils-arm-none-eabi libnewlib-arm-none-eabi
```

### 2. Clone and build

```bash
git clone https://github.com/papaya213/freertos-arm-labs.git
cd freertos-arm-labs/FreeRTOSv10.1.1
mkdir -p build
make clean && make Pi2
```

Build artifacts:

- `freertos.elf` — linked ELF file for inspection and debugging.
- `DiskImg/kernel7.img` — raw ARM32 image loaded by the Raspberry Pi boot firmware.

For example:

```bash
arm-none-eabi-size freertos.elf
arm-none-eabi-readelf -h freertos.elf
ls -lh DiskImg/kernel7.img
```

### 3. Boot on the Raspberry Pi

1. Prepare a FAT32 microSD boot partition using the compatible boot firmware and configuration from the upstream port. If you already have a functioning FreeRTOS boot card, reuse it and back it up first.
2. Copy the newly built `DiskImg/kernel7.img` to the boot partition, replacing the previous image. Keep the compatible firmware and boot configuration unchanged.
3. Safely eject the card, insert it into the powered-off Raspberry Pi 2, and boot.
4. Check the HDMI output for the demo, task list, and scheduler trace after the trace buffer fills (for the Lab 02 implementation).

See [Lab 01](docs/01-cross-compilation.md) for the detailed setup and validation procedure.

## Repository layout

```text
freertos-arm-labs/
├── FreeRTOSv10.1.1/
│   ├── Demo/                  # Application tasks, kernel configuration, tracer
│   ├── FreeRTOS/Source/       # Kernel and architecture-specific ports
│   ├── loader/RaspberryPi/    # SmartStart and platform startup
│   ├── DiskImg/               # Boot files and generated images
│   ├── Makefile
│   └── rpi32.ld               # ARM32 linker script
├── docs/
│   ├── 01-cross-compilation.md
│   └── 02-task-scheduling-tracer.md
├── LICENSE
└── README.md
```

## Planned experiments

- Per-task runtime statistics, scheduling latency, and trace overhead.
- Semaphore contention, mutexes, and priority inheritance.
- Cortex-A7 PMU profiling: cycle counting and supported hardware events.
- Interrupt latency and ISR-to-task handoff.
- Cache, MMU, and memory-access behavior.
- Multicore execution and additional peripheral support.

These are future experiments, not features claimed by the current implementation.

## Upstream and licensing

This project builds on the [LdB-ECM/Raspberry-Pi FreeRTOSv10.1.1 port](https://github.com/LdB-ECM/Raspberry-Pi/tree/master/FreeRTOSv10.1.1) and the [FreeRTOS kernel](https://github.com/FreeRTOS/FreeRTOS-Kernel). The original port provides the platform startup and baseline demo; this repository records incremental lab modifications and their experimental results.

See [LICENSE](LICENSE) and the applicable notices in the upstream source and distributed components.

## Related project

[Linux PCIe Driver Labs](https://github.com/papaya213/linux-pcie-driver-labs) — complementary experiments in Linux device drivers, MMIO, interrupts, DMA, and hardware/software interaction.
