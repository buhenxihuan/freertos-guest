/*
 * AArch64 porting layer for Thread-Metric benchmarks.
 *
 * Implements the 14 functions declared in tm_api.h against the
 * FreeRTOS kernel on AArch64 (QEMU virt / kvmm).
 *
 * Priority mapping: TM 1 (highest) -> FreeRTOS configMAX_PRIORITIES-2,
 *                   TM 31 (lowest) -> FreeRTOS 0.
 *                   Reserve configMAX_PRIORITIES-1 for ISR simulation.
 *
 * Memory pool: O(1) freelist of 128-byte blocks in static buffer.
 *
 * ISR simulation: High-priority task blocked on semaphore.
 *   - tm_cause_interrupt(): gives semaphore -> ISR task runs immediately
 *   - tm_cause_interrupt_sync(): calls handler inline
 */

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "uart.h"
#include "tm_api.h"

/* Constants */
#define TM_MAX_THREADS   10
#define TM_MAX_QUEUES    1
#define TM_MAX_SEMAPHORES 1
#define TM_MAX_POOLS     1

#define TM_STACK_DEPTH   512
#define TM_QUEUE_DEPTH   10
#define TM_QUEUE_MSG_SIZE (4 * sizeof(unsigned long))

/* Memory pool: 128-byte blocks, 2048-byte buffer -> 16 blocks */
#define TM_BLOCK_SIZE    128
#define TM_POOL_SIZE     2048
#define TM_BLOCK_COUNT   (TM_POOL_SIZE / TM_BLOCK_SIZE)

/* Data structures */
static TaskHandle_t tm_thread_array[TM_MAX_THREADS];
static QueueHandle_t tm_queue_array[TM_MAX_QUEUES];
static SemaphoreHandle_t tm_semaphore_array[TM_MAX_SEMAPHORES];

/* Entry function table + trampoline */
static void (*tm_thread_entry_functions[TM_MAX_THREADS])(void);

static void tm_task_trampoline(void *param)
{
    int id = (int)(unsigned long)param;
    tm_thread_entry_functions[id]();
    vTaskDelete(NULL);
}

/* O(1) fixed-block memory pool */
static unsigned char tm_pool_area[TM_MAX_POOLS][TM_POOL_SIZE]
    __attribute__((aligned(sizeof(void *))));

static void *tm_pool_free[TM_MAX_POOLS];

/* ISR simulation */
static SemaphoreHandle_t tm_isr_sem;

/* Weak defaults - overridden by interrupt test sources */
__attribute__((weak)) void tm_interrupt_handler(void) {}
__attribute__((weak)) void tm_interrupt_preemption_handler(void) {}

/* IRQ handler required by FreeRTOS GICv2 port */
#ifndef TIMER_PPI
#define TIMER_PPI 30
#endif

extern void FreeRTOS_Tick_Handler(void);

static volatile unsigned long tick_count = 0;

void vApplicationIRQHandler(uint32_t ulICCIAR)
{
    uint32_t irq = ulICCIAR & 0x3FF;

    /* Only call tick handler for timer interrupt */
    if (irq == TIMER_PPI) {
        tick_count++;
        FreeRTOS_Tick_Handler();
    }
}

/* ISR task at highest priority - waits on semaphore */
static void tm_isr_task_entry(void *param)
{
    (void)param;
    for (;;) {
        xSemaphoreTake(tm_isr_sem, portMAX_DELAY);
        tm_interrupt_handler();
        tm_interrupt_preemption_handler();
    }
}

/* Async interrupt: give semaphore -> ISR task preempts immediately */
void tm_cause_interrupt(void)
{
    xSemaphoreGive(tm_isr_sem);
    /* ISR task at highest priority will preempt us immediately */
}

/* Sync interrupt: call handler inline (no trap overhead) */
void tm_cause_interrupt_sync(void)
{
    tm_interrupt_handler();
}

/* tm_putchar - map to uart */
void tm_putchar(int c)
{
    uart_putc((char)c);
}

/* tm_initialize */
void tm_initialize(void (*test_initialization_function)(void))
{
    /* Create ISR simulation task at highest priority */
    tm_isr_sem = xSemaphoreCreateBinary();
    if (tm_isr_sem == NULL) {
        tm_check_fail("FATAL: ISR semaphore creation failed\n");
    }

    if (xTaskCreate(tm_isr_task_entry, "ISR", TM_STACK_DEPTH, NULL,
                    configMAX_PRIORITIES - 1, NULL) != pdPASS) {
        tm_check_fail("FATAL: ISR task creation failed\n");
    }

    /* Let the test create its threads */
    test_initialization_function();

    /* Start the scheduler - does not return */
    vTaskStartScheduler();
}

/* Thread management */

int tm_thread_create(int thread_id, int priority, void (*entry_function)(void))
{
    BaseType_t status;
    UBaseType_t freertos_prio;

    if (thread_id < 0 || thread_id >= TM_MAX_THREADS ||
        priority < 1 || priority > 31)
        return TM_ERROR;

    /* Invert priority: TM 1 (highest) -> configMAX_PRIORITIES-2,
     * TM 31 (lowest) -> 0. Reserve configMAX_PRIORITIES-1 for ISR.
     */
    freertos_prio = (UBaseType_t)((configMAX_PRIORITIES - 1) - priority);

    tm_thread_entry_functions[thread_id] = entry_function;

    status = xTaskCreate(tm_task_trampoline, "TM", TM_STACK_DEPTH,
                         (void *)(unsigned long)thread_id, freertos_prio,
                         &tm_thread_array[thread_id]);

    if (status != pdPASS)
        return TM_ERROR;

    /* Create in suspended state */
    vTaskSuspend(tm_thread_array[thread_id]);

    return TM_SUCCESS;
}

int tm_thread_resume(int thread_id)
{
    if (thread_id < 0 || thread_id >= TM_MAX_THREADS)
        return TM_ERROR;

    vTaskResume(tm_thread_array[thread_id]);
    return TM_SUCCESS;
}

int tm_thread_suspend(int thread_id)
{
    if (thread_id < 0 || thread_id >= TM_MAX_THREADS)
        return TM_ERROR;

    vTaskSuspend(tm_thread_array[thread_id]);
    return TM_SUCCESS;
}

void tm_thread_relinquish(void)
{
    taskYIELD();
}

void tm_thread_sleep(int seconds)
{
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000U));
}

/* Queue management */

int tm_queue_create(int queue_id)
{
    if (queue_id < 0 || queue_id >= TM_MAX_QUEUES)
        return TM_ERROR;

    tm_queue_array[queue_id] =
        xQueueCreate(TM_QUEUE_DEPTH, TM_QUEUE_MSG_SIZE);

    if (tm_queue_array[queue_id] == NULL)
        return TM_ERROR;

    return TM_SUCCESS;
}

int tm_queue_send(int queue_id, unsigned long *message_ptr)
{
    if (queue_id < 0 || queue_id >= TM_MAX_QUEUES)
        return TM_ERROR;

    if (xQueueSendToBack(tm_queue_array[queue_id], (const void *)message_ptr,
                         0) != pdTRUE)
        return TM_ERROR;

    return TM_SUCCESS;
}

int tm_queue_receive(int queue_id, unsigned long *message_ptr)
{
    if (queue_id < 0 || queue_id >= TM_MAX_QUEUES)
        return TM_ERROR;

    if (xQueueReceive(tm_queue_array[queue_id], (void *)message_ptr, 0) !=
        pdTRUE)
        return TM_ERROR;

    return TM_SUCCESS;
}

/* Semaphore management */

int tm_semaphore_create(int semaphore_id)
{
    if (semaphore_id < 0 || semaphore_id >= TM_MAX_SEMAPHORES)
        return TM_ERROR;

    tm_semaphore_array[semaphore_id] = xSemaphoreCreateBinary();

    if (tm_semaphore_array[semaphore_id] == NULL)
        return TM_ERROR;

    /* Start available (count = 1), matching ThreadX initial count */
    xSemaphoreGive(tm_semaphore_array[semaphore_id]);

    return TM_SUCCESS;
}

int tm_semaphore_get(int semaphore_id)
{
    if (semaphore_id < 0 || semaphore_id >= TM_MAX_SEMAPHORES)
        return TM_ERROR;

    if (xSemaphoreTake(tm_semaphore_array[semaphore_id], 0) != pdTRUE)
        return TM_ERROR;

    return TM_SUCCESS;
}

int tm_semaphore_put(int semaphore_id)
{
    if (semaphore_id < 0 || semaphore_id >= TM_MAX_SEMAPHORES)
        return TM_ERROR;

    if (xSemaphoreGive(tm_semaphore_array[semaphore_id]) != pdTRUE)
        return TM_ERROR;

    return TM_SUCCESS;
}

/* Memory pool management -- O(1) freelist */

int tm_memory_pool_create(int pool_id)
{
    int i;
    unsigned char *base;

    if (pool_id < 0 || pool_id >= TM_MAX_POOLS)
        return TM_ERROR;

    base = tm_pool_area[pool_id];

    /* Build freelist */
    tm_pool_free[pool_id] = (void *)base;
    for (i = 0; i < TM_BLOCK_COUNT - 1; i++) {
        void **block = (void **)(base + (unsigned)i * TM_BLOCK_SIZE);
        *block = (void *)(base + (unsigned)(i + 1) * TM_BLOCK_SIZE);
    }
    {
        void **last =
            (void **)(base + (unsigned)(TM_BLOCK_COUNT - 1) * TM_BLOCK_SIZE);
        *last = NULL;
    }

    return TM_SUCCESS;
}

int tm_memory_pool_allocate(int pool_id, unsigned char **memory_ptr)
{
    void *block;

    if (pool_id < 0 || pool_id >= TM_MAX_POOLS)
        return TM_ERROR;

    block = tm_pool_free[pool_id];

    if (block == NULL)
        return TM_ERROR;

    tm_pool_free[pool_id] = *((void **)block);
    *memory_ptr = (unsigned char *)block;

    return TM_SUCCESS;
}

int tm_memory_pool_deallocate(int pool_id, unsigned char *memory_ptr)
{
    if (pool_id < 0 || pool_id >= TM_MAX_POOLS)
        return TM_ERROR;

    *((void **)memory_ptr) = tm_pool_free[pool_id];
    tm_pool_free[pool_id] = (void *)memory_ptr;

    return TM_SUCCESS;
}
