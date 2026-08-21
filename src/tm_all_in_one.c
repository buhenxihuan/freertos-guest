/*
 * Thread-Metric All-in-One: runs all 8 tests in a single binary.
 *
 * Each test runs for a fixed number of iterations, then moves to the next.
 * Results are printed after each test.
 */

#define COMBINED_BENCHMARK

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "uart.h"
#include "gic.h"
#include "timer.h"
#include "tm_api.h"

/* Test duration follows the original Thread-Metric default (TM_TEST_DURATION,
 * 30 s per test) — do not invent our own value. */
#define TEST_DURATION_TICKS  pdMS_TO_TICKS(TM_TEST_DURATION * 1000)

/* Iterations per test for throughput tests */
#define TEST_ITERATIONS  100000

/* Forward declarations for test functions */
static void run_basic_processing(void);
static void run_cooperative_scheduling(void);
static void run_preemptive_scheduling(void);
static void run_interrupt_processing(void);
static void run_interrupt_preemption(void);
static void run_message_processing(void);
static void run_synchronization(void);
static void run_memory_allocation(void);

/* Test names */
static const char *test_names[] = {
    "Basic Single Thread Processing",
    "Cooperative Scheduling",
    "Preemptive Scheduling",
    "Interrupt Processing",
    "Interrupt Preemption",
    "Message Processing",
    "Synchronization",
    "Memory Allocation"
};

typedef void (*test_func_t)(void);
static test_func_t test_functions[] = {
    run_basic_processing,
    run_cooperative_scheduling,
    run_preemptive_scheduling,
    run_interrupt_processing,
    run_interrupt_preemption,
    run_message_processing,
    run_synchronization,
    run_memory_allocation
};

#define NUM_TESTS 8

/* Shared state for test coordination */
static volatile unsigned long test_counter;
static volatile int test_running;
static TaskHandle_t test_task_handle;

/* Helper: print unsigned long */
static void print_ulong(unsigned long val)
{
    char buf[21];
    int i = 0;
    if (val == 0) {
        uart_putc('0');
        return;
    }
    while (val > 0) {
        buf[i++] = '0' + (val % 10);
        val /= 10;
    }
    while (i > 0)
        uart_putc(buf[--i]);
}

/* Helper: print signed long */
static void print_slong(long val)
{
    if (val < 0) {
        uart_putc('-');
        print_ulong((unsigned long)(-(unsigned long)val));
    } else {
        print_ulong((unsigned long)val);
    }
}

/* Counter accessors for the frequency probe.  CNTFRQ_EL0 reports the
 * counter frequency; CNTVCT_EL0 is the virtual counter. */
static inline uint64_t read_cntfrq(void)
{
    uint64_t v;
    __asm volatile ("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_cntvct(void)
{
    uint64_t v;
    __asm volatile ("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

/* Power off the guest after the benchmark finishes.  Mirrors the
 * system_off() in main.c: under kvmm use its hvc power-off hypercall,
 * otherwise issue PSCI SYSTEM_OFF (0x84000008) via hvc + smc. */
static void system_off(void)
{
#ifdef KVMM
    register uint64_t x0 __asm("x0") = 0;
    register uint64_t x1 __asm("x1") = 1;

    __asm volatile ("hvc #0" : "+r"(x0), "+r"(x1) :: "memory");
#else
    register uint64_t x0 __asm("x0") = 0x84000008ULL;

    __asm volatile ("hvc #0" : "+r"(x0) :: "memory");
    __asm volatile ("smc #0" : "+r"(x0) :: "memory");
#endif

    for (;;)
        __asm volatile ("wfi");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 1: Basic Single Thread Processing
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long basic_counter;
static volatile unsigned long basic_array[1024];

static void basic_task(void *param)
{
    (void)param;
    unsigned long counter_snapshot;

    for (int i = 0; i < 1024; i++)
        basic_array[i] = 0;

    while (test_running) {
        counter_snapshot = basic_counter;
        for (int i = 0; i < 1024; i++)
            basic_array[i] = (basic_array[i] + counter_snapshot) ^ basic_array[i];
        basic_counter++;
    }
    vTaskDelete(NULL);
}

static void run_basic_processing(void)
{
    basic_counter = 0;
    test_running = 1;

    xTaskCreate(basic_task, "Basic", 512, NULL, 1, &test_task_handle);
    vTaskDelay(TEST_DURATION_TICKS);
    test_running = 0;
    vTaskDelay(pdMS_TO_TICKS(100)); /* Wait for task to delete itself */

    uart_puts("  Operations: ");
    print_ulong(basic_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 2: Cooperative Scheduling
 * ═══════════════════════════════════════════════════════════════════ */

#define COOP_TASKS 5
static volatile unsigned long coop_counters[COOP_TASKS];
static volatile int coop_running;

static void coop_task(void *param)
{
    int id = (int)(unsigned long)param;
    while (coop_running) {
        coop_counters[id]++;
        taskYIELD();
    }
    vTaskDelete(NULL);
}

static void run_cooperative_scheduling(void)
{
    TaskHandle_t handles[COOP_TASKS];

    for (int i = 0; i < COOP_TASKS; i++)
        coop_counters[i] = 0;
    coop_running = 1;

    for (int i = 0; i < COOP_TASKS; i++)
        xTaskCreate(coop_task, "Coop", 512, (void *)(unsigned long)i, 2, &handles[i]);

    vTaskDelay(TEST_DURATION_TICKS);
    coop_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    unsigned long total = 0;
    for (int i = 0; i < COOP_TASKS; i++) {
        uart_puts("  Task ");
        print_ulong(i);
        uart_puts(": ");
        print_ulong(coop_counters[i]);
        uart_puts(" operations\n");
        total += coop_counters[i];
    }
    uart_puts("  Total: ");
    print_ulong(total);
    uart_puts(" operations\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 3: Preemptive Scheduling
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long preempt_counter;
static volatile int preempt_running;
static SemaphoreHandle_t preempt_sem;

static void preempt_high_task(void *param)
{
    (void)param;
    /* Bounded wait so the task wakes periodically to notice preempt_running
     * clearing and can exit before run_preemptive_scheduling() calls
     * vSemaphoreDelete() -- otherwise it stays blocked on the semaphore and
     * trips vQueueDelete()'s "waiters not empty" configASSERT. */
    while (preempt_running) {
        if (xSemaphoreTake(preempt_sem, pdMS_TO_TICKS(10)) == pdTRUE) {
            preempt_counter++;
        }
    }
    vTaskDelete(NULL);
}

static void preempt_low_task(void *param)
{
    (void)param;
    while (preempt_running) {
        xSemaphoreGive(preempt_sem);
        taskYIELD();
    }
    vTaskDelete(NULL);
}

static void run_preemptive_scheduling(void)
{
    preempt_counter = 0;
    preempt_running = 1;
    preempt_sem = xSemaphoreCreateBinary();

    xTaskCreate(preempt_high_task, "PreH", 512, NULL, 3, NULL);
    xTaskCreate(preempt_low_task, "PreL", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    preempt_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    vSemaphoreDelete(preempt_sem);

    uart_puts("  Preemptions: ");
    print_ulong(preempt_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 4: Interrupt Processing
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long irq_counter;
static SemaphoreHandle_t irq_sem;

/* ISR simulation task */
static void isr_sim_task(void *param)
{
    (void)param;
    while (1) {
        xSemaphoreTake(irq_sem, portMAX_DELAY);
        irq_counter++;
    }
}

static void irq_gen_task(void *param)
{
    (void)param;
    while (test_running) {
        xSemaphoreGive(irq_sem);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    vTaskDelete(NULL);
}

static void run_interrupt_processing(void)
{
    irq_counter = 0;
    test_running = 1;
    irq_sem = xSemaphoreCreateBinary();

    xTaskCreate(isr_sim_task, "ISR", 512, NULL, 4, NULL);
    xTaskCreate(irq_gen_task, "IRQGen", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    test_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    uart_puts("  Interrupts: ");
    print_ulong(irq_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 5: Interrupt Preemption
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long irq_preempt_counter;
static volatile int irq_preempt_running;
static SemaphoreHandle_t irq_preempt_sem;

static void irq_preempt_handler_task(void *param)
{
    (void)param;
    while (1) {
        xSemaphoreTake(irq_preempt_sem, portMAX_DELAY);
        irq_preempt_counter++;
    }
}

static void irq_preempt_gen_task(void *param)
{
    (void)param;
    while (irq_preempt_running) {
        xSemaphoreGive(irq_preempt_sem);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    vTaskDelete(NULL);
}

static void run_interrupt_preemption(void)
{
    irq_preempt_counter = 0;
    irq_preempt_running = 1;
    irq_preempt_sem = xSemaphoreCreateBinary();

    xTaskCreate(irq_preempt_handler_task, "IRQPH", 512, NULL, 4, NULL);
    xTaskCreate(irq_preempt_gen_task, "IRQPG", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    irq_preempt_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    uart_puts("  Preempted interrupts: ");
    print_ulong(irq_preempt_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 6: Message Processing
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long msg_counter;
static volatile int msg_running;
static QueueHandle_t msg_queue;

static void msg_task(void *param)
{
    (void)param;
    unsigned long msg[4];

    while (msg_running) {
        if (xQueueSendToBack(msg_queue, msg, 0) == pdTRUE) {
            if (xQueueReceive(msg_queue, msg, 0) == pdTRUE)
                msg_counter++;
        }
    }
    vTaskDelete(NULL);
}

static void run_message_processing(void)
{
    msg_counter = 0;
    msg_running = 1;
    msg_queue = xQueueCreate(10, 4 * sizeof(unsigned long));

    xTaskCreate(msg_task, "Msg", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    msg_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    vQueueDelete(msg_queue);

    uart_puts("  Messages: ");
    print_ulong(msg_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 7: Synchronization
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long sync_counter;
static volatile int sync_running;
static SemaphoreHandle_t sync_sem;

static void sync_task(void *param)
{
    (void)param;
    while (sync_running) {
        xSemaphoreTake(sync_sem, portMAX_DELAY);
        sync_counter++;
        xSemaphoreGive(sync_sem);
    }
    vTaskDelete(NULL);
}

static void run_synchronization(void)
{
    sync_counter = 0;
    sync_running = 1;
    sync_sem = xSemaphoreCreateBinary();
    xSemaphoreGive(sync_sem);  /* Start available */

    xTaskCreate(sync_task, "Sync", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    sync_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    vSemaphoreDelete(sync_sem);

    uart_puts("  Sync operations: ");
    print_ulong(sync_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Test 8: Memory Allocation
 * ═══════════════════════════════════════════════════════════════════ */

static volatile unsigned long mem_counter;
static volatile int mem_running;

#define MEM_BLOCK_SIZE 128
#define MEM_POOL_SIZE  2048
#define MEM_BLOCK_COUNT (MEM_POOL_SIZE / MEM_BLOCK_SIZE)

static unsigned char mem_pool[MEM_POOL_SIZE] __attribute__((aligned(8)));
static void *mem_free_list;

static void mem_init_pool(void)
{
    mem_free_list = (void *)mem_pool;
    for (int i = 0; i < MEM_BLOCK_COUNT - 1; i++) {
        void **block = (void **)(mem_pool + i * MEM_BLOCK_SIZE);
        *block = (void *)(mem_pool + (i + 1) * MEM_BLOCK_SIZE);
    }
    void **last = (void **)(mem_pool + (MEM_BLOCK_COUNT - 1) * MEM_BLOCK_SIZE);
    *last = NULL;
}

static void *mem_alloc(void)
{
    if (mem_free_list == NULL) return NULL;
    void *block = mem_free_list;
    mem_free_list = *((void **)block);
    return block;
}

static void mem_free(void *ptr)
{
    *((void **)ptr) = mem_free_list;
    mem_free_list = ptr;
}

static void mem_task(void *param)
{
    (void)param;
    while (mem_running) {
        void *block = mem_alloc();
        if (block) {
            mem_free(block);
            mem_counter++;
        }
    }
    vTaskDelete(NULL);
}

static void run_memory_allocation(void)
{
    mem_counter = 0;
    mem_running = 1;
    mem_init_pool();

    xTaskCreate(mem_task, "Mem", 512, NULL, 2, NULL);

    vTaskDelay(TEST_DURATION_TICKS);
    mem_running = 0;
    vTaskDelay(pdMS_TO_TICKS(200));

    uart_puts("  Alloc/dealloc cycles: ");
    print_ulong(mem_counter);
    uart_puts("\n");
}

/* ═══════════════════════════════════════════════════════════════════
 * Main control task
 * ═══════════════════════════════════════════════════════════════════ */

static void control_task(void *param)
{
    (void)param;

    uart_puts("\n========================================\n");
    uart_puts("  Thread-Metric All-in-One Benchmark\n");
    uart_puts("========================================\n");
    uart_puts("  Duration per test: ");
    print_ulong(TM_TEST_DURATION);
    uart_puts(" seconds\n");
    uart_puts("  Tests: 8\n");
    uart_puts("========================================\n");

    /* ── Frequency probe ──
     * Delays 100 ticks (nominal 1.000 s at 100 Hz) and prints how many
     * CNTVCT counts elapsed.  Pair this with an EXTERNAL wall-clock
     * measurement of the "start"→"end" lines below:
     *   - vct_delta == cntfrq          ⟹ virtual counter & tick agree
     *   - but external Δt ≠ 1.000 s    ⟹ CNTFRQ_EL0 ≠ counter's real rate
     *                                    (the global frequency bug)
     *   - vct_delta != cntfrq          ⟹ physical vs virtual counter
     *                                    rate/offset divergence
     * Note: a globally misreported CNTFRQ scales counter & tick equally,
     * so this stays self-consistent -- only the external clock reveals it. */
    {
        uint64_t freq = read_cntfrq();
        uint64_t t0, t1;

        uart_puts("\n[FREQ-PROBE] cntfrq=");
        print_ulong(freq);
        uart_puts(" Hz, tick=");
        print_ulong(configTICK_RATE_HZ);
        uart_puts(" Hz\n");
        uart_puts("[FREQ-PROBE] start: 100 ticks (nominal 1.000s)\n");
        t0 = read_cntvct();
        vTaskDelay(100);
        t1 = read_cntvct();
        uart_puts("[FREQ-PROBE] end: vct_delta=");
        print_ulong(t1 - t0);
        uart_puts(" (expect ");
        print_ulong(freq);
        uart_puts(")\n");
    }

    for (int i = 0; i < NUM_TESTS; i++) {
        uart_puts("\n[");
        print_ulong(i + 1);
        uart_puts("/");
        print_ulong(NUM_TESTS);
        uart_puts("] ");
        uart_puts(test_names[i]);
        uart_puts("\n");

        test_functions[i]();
    }

    uart_puts("\n========================================\n");
    uart_puts("  All tests completed!\n");
    uart_puts("========================================\n");

    /* All tests done — power off the guest so QEMU/kvmm exits. */
    system_off();
}

/* ═══════════════════════════════════════════════════════════════════
 * Entry point
 * ═══════════════════════════════════════════════════════════════════ */

void tm_main(void)
{
    /* Highest priority: control_task must always preempt the worker tasks
     * (max worker prio is 4) so each test ends on time instead of being
     * starved by non-blocking workers like the cooperative tasks. */
    xTaskCreate(control_task, "Ctrl", 1024, NULL,
                configMAX_PRIORITIES - 1, NULL);
    vTaskStartScheduler();

    /* Should never reach here */
    for (;;)
        __asm volatile("wfi");
}
