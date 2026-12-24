#include <stdint.h>
#include <string.h>
#include "rpi-SmartStart.h"
#include "emb-stdio.h"
#include "FreeRTOS.h"
#include "task.h"
#include "rpi-Irq.h"
#include "semphr.h"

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

void DoProgress(char label[], int step, int total, int x, int y, COLORREF col)
{
	//progress width
	const int pwidth = 72;
	int len = strlen(label);

	//minus label len
	int width = (pwidth - len)*BitFontWth;
	int pos = (step * width) / total;

	int percent = (step * 100) / total;

	GotoXY(x, y);
	printf("%s[", label);

	//fill progress bar with =
	//COLORREF orgPen = SetDCPenColor(0, col);
	COLORREF orgBrush = SetDCBrushColor(0, col);
	Rectangle(0, (len + 1)*BitFontWth, y*BitFontHt + 2, pos + (len + 1)*BitFontWth, (y + 1)*BitFontHt - 4);

	//SetDCPenColor(0, 0);
	SetDCBrushColor(0, 0);
	Rectangle(0, pos+(len + 1)*BitFontWth, y*BitFontHt + 2, (pwidth + 1)*BitFontWth, (y + 1)*BitFontHt - 4);

	//SetDCPenColor(0, orgPen);
	SetDCBrushColor(0, orgBrush);

	GotoXY(pwidth + 1, y);
	printf("] %3i%%\n", percent);
}


static xSemaphoreHandle barSemaphore = { 0 };

void task1(void *pParam) {
	COLORREF col = 0xFFFF0000;
	int total = 1000;
	int step = 0;
	int dir = 1;
	while (1) {
		step += dir;
		if ((step == total) || (step == 0)) dir = -dir;

		if (xSemaphoreTake(barSemaphore, 40) == pdTRUE)
		{

			DoProgress("HARE  ", step, total, 0, 10, col);

			/* We have finished accessing the shared resource.  Release the
			semaphore. */
			xSemaphoreGive(barSemaphore);
		}
		vTaskDelay(10);
	}
}

void task2(void *pParam) {
	COLORREF col = 0xFF0000FF;
	int total = 1000;
	int step = 0;
	int dir = 1;
	while (1) {
		step += dir;
		if ((step == total) || (step == 0)) dir = -dir;
		if (xSemaphoreTake(barSemaphore, 40) == pdTRUE)
		{

			DoProgress("TURTLE", step, total, 0, 12, col);

			/* We have finished accessing the shared resource.  Release the
			semaphore. */
			xSemaphoreGive(barSemaphore);
		}
		vTaskDelay(35);

	}
}


/* Lab 3: BCM2836, core 0, GPIO17/27 active low. */
#define LAB_REG(offset) (*(volatile uint32_t *)(uintptr_t)(RPi_IO_Base_Addr + (offset)))
#define BUTTON_MASK ((1u << 17) | (1u << 27))
#define BUTTON_RELEASE_US 25000u
#define GPIO0_IRQ (1u << (49 - 32))
#define LAB_DSB() __asm__ volatile("dsb sy" ::: "memory")

typedef struct {
    TaskHandle_t handle;
    unsigned pin;
    volatile uint32_t raw, accepted, runs, stamp, latency;
    volatile uint32_t outstanding;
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

static void buttonTask(void *arg)
{
    Button *b = arg;
    /* Low starts after the high task has blocked and the scheduler is live. */
    if (b == &buttons[1]) armButtons();
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY)) {
            b->latency = SYSTEM_TIMER_CLO - b->stamp;
            ++b->runs;
            b->outstanding = 0;
        }
    }
}

static void showButtons(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        Button *b = &buttons[i];
        taskENTER_CRITICAL();
        unsigned raw = b->raw, accepted = b->accepted;
        unsigned runs = b->runs, latency = b->latency;
        taskEXIT_CRITICAL();
        GotoXY(0, 8 + i);
        printf("GPIO%u L=%u raw=%u ok=%u run=%u last=%u us          ",
               b->pin, (unsigned)gpio_input(b->pin), raw, accepted, runs, latency);
    }
}

static bool lit = false;
void task3(void *pvParameters)
{
	/* As per most tasks, this task is implemented in an infinite loop. */
	for (;; )
	{
		/* Print out the name of this task AND the number of times ulIdleCycleCount has been incremented. */
		if (xSemaphoreTake(barSemaphore, 40) == pdTRUE)
		{
			showButtons();
			GotoXY(0, 14);
			printf("Cpu usage: %u%%    FreeRTOS: %s\n", xLoadPercentCPU(), tskKERNEL_VERSION_NUMBER);
			xSemaphoreGive(barSemaphore);
		}
		if (lit) lit = false; else lit = true;							// Flip lit flag
		set_Activity_LED(lit);											// Turn LED on/off as per new flag
		vTaskDelay(configTICK_RATE_HZ);
	}
}

void task4 (void *pParam) {
	char buf[512];
	while (1) 
	{
		if (xSemaphoreTake(barSemaphore, 40) == pdTRUE)
		{
			GotoXY(0, 15);
			printf("[Task]       [State]  [Prio]  [Stack] [Num]\n");
			vTaskList(&buf[0]);
			printf("%s", buf);
			printf("\n");

			TraceDump();
			/* We have finished accessing the shared resource.  Release the
			semaphore. */
			xSemaphoreGive(barSemaphore);
		}
		vTaskDelay(10000);
	}
}


void main (void)
{
	Init_EmbStdio(WriteText);										// Initialize embedded stdio
	PiConsole_Init(0, 0, 0, printf);								// Auto resolution console, message to screen
	displaySmartStart(printf);										// Display smart start details
	ARM_setmaxspeed(printf);										// ARM CPU to max speed
	printf("Task tick rate: %u\n", configTICK_RATE_HZ);
	/* Attempt to create a semaphore. */
	vSemaphoreCreateBinary(barSemaphore);

	if (barSemaphore != NULL)
	{
		/* The semaphore can now be used. Its handle is stored in the
		xSemahore variable.  Calling xSemaphoreTake() on the semaphore here
		will fail until the semaphore has first been given. */
		xSemaphoreGive(barSemaphore);
	}

	xTaskCreate(task1, "HARE  ", 2048, NULL, 4, NULL);
	xTaskCreate(task2, "TURTLE", 2048, NULL, 4, NULL);
	xTaskCreate(task3, "TIMER ", 2048, NULL, 3, NULL);
	xTaskCreate(task4, "DETAIL", 2048, NULL, 2, NULL);

	if (xTaskCreate(buttonTask, "BTN_H", 1024, &buttons[0], 5, &buttons[0].handle) != pdPASS ||
	    xTaskCreate(buttonTask, "BTN_L", 1024, &buttons[1], 1, &buttons[1].handle) != pdPASS) {
		printf("Button task creation failed\n");
		for (;;) {}
	}
	vTaskStartScheduler();
	/*
	 *	We should never get here, but just in case something goes wrong,
	 *	we'll place the CPU into a safe loop.
	 */
	while (1) {
	}
}


