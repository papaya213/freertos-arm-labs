#include <stdint.h>
#include <string.h>
#include "rpi-SmartStart.h"
#include "emb-stdio.h"
#include "FreeRTOS.h"
#include "task.h"
#include "rpi-Irq.h"

#define TRACE_CAPACITY 128U

#define SYSTEM_TIMER_CLO \
    (*(volatile uint32_t *)0x3F003004U)

typedef struct {
    uint32_t timestamp_us;
    uint32_t task_id;
} TraceEvent;

static TraceEvent trace_buffer[TRACE_CAPACITY];

static volatile unsigned int trace_count = 0;
/* Keep tracking even when the original 128-event boot trace is full.
 * This is the same uxTCBNumber as the task list [Num] column.
 */
static volatile uint32_t currentTraceTaskId = 0; /* zero = not yet known */

/* Approximate CPU load from scheduled non-IDLE time on core 0.
 * No extra timer reads on switches that do not cross the IDLE boundary.
 * IRQ time is attributed to the interrupted task, not separately measured.
 * All timestamps/accumulators are modular 32-bit microseconds.
 */
static TaskHandle_t volatile idleHandle;
static volatile bool idleActive;
static volatile uint32_t idleStarted, idleTotal;
static uint32_t cpuWindowStart, idleWindowStart;

static void accountIdleSwitch(const void *nextTask)
{
    TaskHandle_t idle = idleHandle;
    if (!idle) return;
    bool nextIdle = nextTask == idle;
    if (nextIdle == idleActive) return;
    uint32_t now = SYSTEM_TIMER_CLO;
    if (idleActive) idleTotal += now - idleStarted;
    else idleStarted = now;
    idleActive = nextIdle;
}

/* Called once, in TIMER after the scheduler has created IDLE. */
static void initCpuAccounting(void)
{
    TaskHandle_t handle = xTaskGetIdleTaskHandle();
    taskENTER_CRITICAL();
    cpuWindowStart = SYSTEM_TIMER_CLO;
    idleWindowStart = idleTotal = 0;
    idleActive = false; /* TIMER is executing now, not IDLE. */
    idleHandle = handle;
    taskEXIT_CRITICAL();
}

static unsigned readCpuUsage(void)
{
    taskENTER_CRITICAL();
    uint32_t now = SYSTEM_TIMER_CLO;
    uint32_t totalIdle = idleTotal;
    if (idleActive) totalIdle += now - idleStarted;
    uint32_t elapsed = now - cpuWindowStart;
    uint32_t idle = totalIdle - idleWindowStart;
    cpuWindowStart = now;
    idleWindowStart = totalIdle;
    taskEXIT_CRITICAL();

    /* Invalid/initial window is not a percentage; PC displays N/A. */
    if (!elapsed || idle > elapsed || !idleHandle) return UINT32_MAX;
    return (unsigned)(((uint64_t)(elapsed - idle) * 100u + elapsed / 2u) / elapsed);
}

void vSchedTraceIn(unsigned int task_id, const void *task_handle)
{
    currentTraceTaskId = task_id;
    accountIdleSwitch(task_handle);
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

/* Headless workloads: keep task periods and the original step counters.
 * Drawing is removed. Optional synthetic work is a wall-time busy loop
 * with IRQs enabled (zero by default). It does not emulate framebuffer I/O.
 */
#ifndef LAB_HARE_WORK_US
#define LAB_HARE_WORK_US 0u
#endif
#ifndef LAB_TURTLE_WORK_US
#define LAB_TURTLE_WORK_US 0u
#endif

static volatile unsigned harePercent, turtlePercent;

static void progressWork(volatile unsigned *percent, unsigned delay,
                         uint32_t workUs)
{
    int step = 0, dir = 1;
    for (;;) {
        step += dir;
        if (step == 0 || step == 1000) dir = -dir;
        *percent = (unsigned)step / 10u;
        if (workUs) {
            uint32_t start = SYSTEM_TIMER_CLO;
            while ((uint32_t)(SYSTEM_TIMER_CLO - start) < workUs) {}
        }
        vTaskDelay(pdMS_TO_TICKS(delay));
    }
}

void task1(void *arg)
{
    (void)arg;
    progressWork(&harePercent, 10, LAB_HARE_WORK_US);
}

void task2(void *arg)
{
    (void)arg;
    progressWork(&turtlePercent, 35, LAB_TURTLE_WORK_US);
}

/* Lab 3: BCM2836, core 0, GPIO17/27 active low. */
#define LAB_REG(offset) (*(volatile uint32_t *)(uintptr_t)(RPi_IO_Base_Addr + (offset)))
#define BUTTON_MASK ((1u << 17) | (1u << 27))
#define BUTTON_RELEASE_US 25000u
#define LATENCY_WINDOW 256U
#define GPIO0_IRQ (1u << (49 - 32))
#define LAB_DSB() __asm__ volatile("dsb sy" ::: "memory")

typedef struct {
    uint32_t us;
    uint32_t irqTaskId;
} LatencySample;

typedef struct {
    TaskHandle_t handle;
    unsigned pin;
    volatile uint32_t raw, accepted, runs, stamp, latency;
    volatile uint32_t outstanding;
    volatile uint32_t pendingIrqTask;
    /* Fixed rolling window, one writer (the corresponding button task). */
    volatile LatencySample samples[LATENCY_WINDOW];
    volatile unsigned sampleNext, sampleCount;
    /* IRQ-side state: require a stable release before accepting a new press. */
    bool pressArmed;
    bool trackingRelease;
    uint32_t releaseSince;
} Button;

static Button buttons[2] = { { .pin = 17 }, { .pin = 27 } };
static volatile unsigned buttonsArmed;

static void armButtons(void)
{
    taskENTER_CRITICAL();
    gpio_setup(17, GPIO_INPUT);
    gpio_setup(27, GPIO_INPUT);
    /* Legacy GPPUD: 2 = pull up. SmartStart's enum labels are reversed. */
    LAB_REG(0x200094) = 2u;
    LAB_DSB();
    timer_wait(5);
    LAB_REG(0x200098) = BUTTON_MASK;
    LAB_DSB();
    timer_wait(5);
    LAB_REG(0x200094) = 0;
    LAB_REG(0x200098) = 0;
    LAB_REG(0x200040) = BUTTON_MASK;  /* GPEDS0: write one to clear */
    LAB_REG(0x200058) |= BUTTON_MASK; /* GPFEN0: keep both enables */
    buttonsArmed = 1;
    LAB_DSB();
    LAB_REG(0xb214) = GPIO0_IRQ;     /* Enable IRQs 2, write one to set */
    LAB_DSB();
    taskEXIT_CRITICAL();
}

BaseType_t labButtonIRQ(void)
{
    BaseType_t wake = pdFALSE;
    if (!buttonsArmed)
        return pdFALSE;

    /* labDispatchIRQ calls this on every IRQ, including the 1 ms Timer Tick.
     * Only read/clear edge events when the GPIO bank IRQ is pending.
     */
    uint32_t bits = 0;
    if (LAB_REG(0xb208) & GPIO0_IRQ) {
        LAB_DSB();
        bits = LAB_REG(0x200040) & BUTTON_MASK;
        LAB_REG(0x200040) = bits;
        LAB_DSB();
    }

    uint32_t now = SYSTEM_TIMER_CLO;
    uint32_t levels = LAB_REG(0x200034); /* GPLEV0: high = released */
    /* labDispatchIRQ has not yet called vTaskSwitchContext(). */
    uint32_t interruptedTask = bits ? currentTraceTaskId : 0;

    for (unsigned i = 0; i < 2; ++i) {
        Button *b = &buttons[i];
        uint32_t mask = 1u << b->pin;

        if (bits & mask) {
            ++b->raw;
            /* Any falling edge invalidates the current release window,
             * even when the pin has already bounced back high.
             */
            b->trackingRelease = false;
            if (b->pressArmed && !b->outstanding) {
                b->pressArmed = false;
                b->stamp = now;
                b->pendingIrqTask = interruptedTask;
                ++b->accepted;
                b->outstanding = 1;
                vTaskNotifyGiveFromISR(b->handle, &wake);
            }
        }

        if (!b->pressArmed) {
            if (!(levels & mask)) {
                b->trackingRelease = false;
            } else if (!b->trackingRelease) {
                b->releaseSince = now;
                b->trackingRelease = true;
            } else if (!b->outstanding &&
                       (uint32_t)(now - b->releaseSince) >= BUTTON_RELEASE_US) {
                /* Re-arm only after release, not after time since press. */
                b->pressArmed = true;
                b->trackingRelease = false;
            }
        }
    }
    return wake;
}

/* Take the end timestamp before recording anything in the button task.
 * A short critical section publishes the completed sample atomically.
 */
static void recordLatency(Button *b, uint32_t latency)
{
    taskENTER_CRITICAL();
    unsigned next = b->sampleNext;
    b->samples[next].us = latency;
    b->samples[next].irqTaskId = b->pendingIrqTask;
    b->sampleNext = (next + 1u) % LATENCY_WINDOW;
    if (b->sampleCount < LATENCY_WINDOW) ++b->sampleCount;
    b->latency = latency;
    ++b->runs; /* generation of the ring buffer */
    b->outstanding = 0;
    taskEXIT_CRITICAL();
}

static void buttonTask(void *arg)
{
    Button *b = arg;
    /* Low starts after the high task has blocked and the scheduler is live. */
    if (b == &buttons[1]) armButtons();
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY)) {
            uint32_t elapsed = SYSTEM_TIMER_CLO - b->stamp;
            recordLatency(b, elapsed);
        }
    }
}

/* Pi 2B V1.1: PL011, GPIO14 (TX) / GPIO15 (RX), 115200 8N1.
 * No UART interrupts or DMA: pump the hardware FIFO from LOG at priority 0.
 */
#define LAB_UART_BAUD 115200u
#define UART_DR   LAB_REG(0x201000)
#define UART_FR   LAB_REG(0x201018)
#define UART_LCRH LAB_REG(0x20102c)
#define UART_CR   LAB_REG(0x201030)
#define UART_IMSC LAB_REG(0x201038)
#define UART_ICR  LAB_REG(0x201044)
#define UART_DMACR LAB_REG(0x201048)
#define UART_TXFF (1u << 5)
#define UART_RXFE (1u << 4)
#define LOG_PERIOD_TICKS pdMS_TO_TICKS(250)
#define STATUS_PERIOD_TICKS pdMS_TO_TICKS(2000)
#define SAMPLE_BUDGET 16u

static bool uartInit(void)
{
    if (!pl011_uart_init(LAB_UART_BAUD)) return false;
    /* The BSP disables FIFOs despite its comment; enable them explicitly. */
    UART_CR = 0;
    LAB_DSB();
    UART_IMSC = 0;
    UART_ICR = 0x7ffu;
    UART_DMACR = 0;
    UART_LCRH = (3u << 5) | (1u << 4); /* 8N1, FIFO enabled */
    LAB_DSB();
    UART_CR = (1u << 9) | (1u << 8) | 1u; /* RXE, TXE, UARTEN */
    LAB_DSB();
    return true;
}

/* Only used before vTaskStartScheduler, for boot diagnostics. */
static void bootOutput(char *text)
{
    for (; *text; ++text) {
        if (*text == '\n') pl011_uart_putc('\r');
        pl011_uart_putc(*text);
    }
}

/* LOG is the only runtime UART writer. No locks held across I/O, no polling
 * spin: at most 32 writes per burst; sleep a tick if more data remains.
 */
static void uartSend(const char *text)
{
    while (*text) {
        unsigned budget = 32;
        while (*text && budget && !(UART_FR & UART_TXFF)) {
            UART_DR = (uint8_t)*text++;
            --budget;
        }
        LAB_DSB();
        if (*text) vTaskDelay(1);
    }
}

static volatile unsigned cpuUsage = UINT32_MAX;
static bool lit;
void task3(void *arg)
{
    (void)arg;
    initCpuAccounting();
    for (;;) {
        lit = !lit;
        set_Activity_LED(lit);
        vTaskDelay(configTICK_RATE_HZ);
        cpuUsage = readCpuUsage(); /* actual elapsed 1 s window */
    }
}

/* Sequence numbers are the cumulative completed-sample count, modulo 2^32.
 * Copy only one sample while IRQs are masked. Never wait for the producer.
 */
static bool nextSample(const Button *b, uint32_t *cursor,
                       LatencySample *sample, uint32_t *lost)
{
    taskENTER_CRITICAL();
    uint32_t end = b->runs;
    unsigned count = b->sampleCount;
    uint32_t pending = end - *cursor;
    *lost = 0;
    if (pending > count) {
        *lost = pending - count;
        *cursor = end - count;
        pending = count;
    }
    if (!pending) {
        taskEXIT_CRITICAL();
        return false;
    }
    unsigned index = (b->sampleNext + LATENCY_WINDOW - pending) % LATENCY_WINDOW;
    sample->us = b->samples[index].us;
    sample->irqTaskId = b->samples[index].irqTaskId;
    ++*cursor;
    taskEXIT_CRITICAL();
    return true;
}

static void sendSamples(uint32_t *cursor, unsigned i)
{
    const Button *b = &buttons[i];
    char line[96];
    for (unsigned j = 0; j < SAMPLE_BUDGET; ++j) {
        LatencySample sample;
        uint32_t lost;
        bool valid = nextSample(b, cursor, &sample, &lost);
        if (lost) {
            snprintf(line, sizeof(line), "DROP,%u,%u\r\n", b->pin, (unsigned)lost);
            uartSend(line);
        }
        if (!valid) break;
        snprintf(line, sizeof(line), "LAT,%u,%u,%u,%u\r\n",
                 b->pin, (unsigned)*cursor, (unsigned)sample.us,
                 (unsigned)sample.irqTaskId);
        uartSend(line);
    }
}

static void sendStatus(void)
{
    char line[128];
    for (unsigned i = 0; i < 2; ++i) {
        const Button *b = &buttons[i];
        taskENTER_CRITICAL();
        unsigned raw = b->raw, accepted = b->accepted;
        unsigned runs = b->runs, last = b->latency;
        unsigned src = b->sampleCount ?
            b->samples[(b->sampleNext + LATENCY_WINDOW - 1u) % LATENCY_WINDOW].irqTaskId : 0;
        taskEXIT_CRITICAL();
        snprintf(line, sizeof(line), "BUTTON,%u,%u,%u,%u,%u,%u,%u\r\n",
                 b->pin, (unsigned)gpio_input(b->pin), raw, accepted, runs, last, src);
        uartSend(line);
    }
    snprintf(line, sizeof(line), "STATUS,%u,%u,%u,%u\r\n",
             (unsigned)xTaskGetTickCount(), cpuUsage, harePercent, turtlePercent);
    uartSend(line);
}

/* Expensive kernel task/stack scan is explicitly requested, not periodic. */
static void sendTaskList(void)
{
    char buf[512];
    uartSend("TASKS_BEGIN\r\n[Task]\t[State]\t[Prio]\t[Stack]\t[Num]\r\n");
    vTaskList(buf);
    uartSend(buf);
    uartSend("\r\nTASKS_END\r\n");
}

/* Boot trace remains in RAM; dump only on request, never live stream switches. */
static void sendBootTrace(void)
{
    char line[96];
    unsigned n = trace_count;
    if (n > TRACE_CAPACITY) n = TRACE_CAPACITY;
    snprintf(line, sizeof(line), "TRACE_BEGIN,%u\r\n", n);
    uartSend(line);
    if (n) {
        uint32_t base = trace_buffer[0].timestamp_us;
        for (unsigned j = 0; j < n; ++j) {
            snprintf(line, sizeof(line), "TRACE,%u,%u\r\n",
                     (unsigned)(trace_buffer[j].timestamp_us - base),
                     (unsigned)trace_buffer[j].task_id);
            uartSend(line);
        }
    }
    uartSend("TRACE_END\r\n");
}

static void replayWindow(uint32_t cursor[2])
{
    taskENTER_CRITICAL();
    for (unsigned i = 0; i < 2; ++i)
        cursor[i] = buttons[i].runs - buttons[i].sampleCount;
    taskEXIT_CRITICAL();
    uartSend("REPLAY\r\n");
}

static void loggerTask(void *arg)
{
    (void)arg;
    uint32_t cursor[2] = {0, 0};
    bool streaming = true;
    TickType_t lastStatus = xTaskGetTickCount() - STATUS_PERIOD_TICKS;
    uartSend("READY,1,256\r\n");
    for (;;) {
        /* RX is also polled; commands are optional and bounded per pass. */
        for (unsigned j = 0; j < 16 && !(UART_FR & UART_RXFE); ++j) {
            uint32_t data = UART_DR;
            if (data & 0xf00u) continue; /* framing/parity/break/overrun */
            switch ((uint8_t)data) {
                case 't': sendTaskList(); break;
                case 'b': sendBootTrace(); break;
                case 's': sendStatus(); break;
                case 'r': replayWindow(cursor); break;
                case 'p':
                    streaming = !streaming;
                    uartSend(streaming ? "STREAM,ON\r\n" : "STREAM,OFF\r\n");
                    break;
                case '?':
                    uartSend("HELP t=tasks b=boot-trace s=status r=replay p=pause/resume\r\n");
                    break;
                default: break;
            }
        }
        if (streaming) {
            sendSamples(&cursor[0], 0);
            sendSamples(&cursor[1], 1);
            TickType_t now = xTaskGetTickCount();
            if ((TickType_t)(now - lastStatus) >= STATUS_PERIOD_TICKS) {
                lastStatus = now;
                sendStatus();
            }
        }
        vTaskDelay(LOG_PERIOD_TICKS ? LOG_PERIOD_TICKS : 1);
    }
}

void main(void)
{
    /* No framebuffer allocation, console init, font renderer or graphics I/O. */
    bool speedOK = ARM_setmaxspeed(NULL);
    if (!uartInit()) {
        /* Could not configure serial; signal failure with the activity LED. */
        for (;;) {
            set_Activity_LED(true); timer_wait(100000);
            set_Activity_LED(false); timer_wait(100000);
        }
    }
    Init_EmbStdio(bootOutput);
    displaySmartStart(printf);
    printf("ARM max speed request: %s\n", speedOK ? "OK" : "FAILED");
    printf("FreeRTOS %s, tick %u Hz, PL011 115200 8N1\n",
           tskKERNEL_VERSION_NUMBER, (unsigned)configTICK_RATE_HZ);
    printf("CPU load: scheduled non-IDLE time (core 0)\n");
    printf("HARE/TURTLE work us: %u/%u\n", (unsigned)LAB_HARE_WORK_US,
           (unsigned)LAB_TURTLE_WORK_US);
    printf("BOOT,1,256,115200\n");

    if (xTaskCreate(task1, "HARE  ", 2048, NULL, 4, NULL) != pdPASS ||
        xTaskCreate(task2, "TURTLE", 2048, NULL, 4, NULL) != pdPASS ||
        xTaskCreate(task3, "TIMER ", 2048, NULL, 3, NULL) != pdPASS ||
        xTaskCreate(loggerTask, "LOG", 2048, NULL, 0, NULL) != pdPASS ||
        xTaskCreate(buttonTask, "BTN_H", 1024, &buttons[0], 5, &buttons[0].handle) != pdPASS ||
        xTaskCreate(buttonTask, "BTN_L", 1024, &buttons[1], 1, &buttons[1].handle) != pdPASS) {
        printf("Task creation failed\n");
        for (;;) {}
    }
    vTaskStartScheduler();
    for (;;) {}
}
