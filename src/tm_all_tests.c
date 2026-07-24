/*
 * Thread-Metric All-in-One: runs all 8 tests sequentially.
 *
 * Each test runs for TM_TEST_CYCLES rounds (default 1 = 30 seconds).
 * After all tests complete, prints summary and halts.
 */

#define COMBINED_BENCHMARK

#include "FreeRTOS.h"
#include "task.h"
#include "uart.h"
#include "gic.h"
#include "timer.h"
#include "tm_api.h"

/* Test entry points */
extern void tm_basic_processing_initialize(void);
extern void tm_cooperative_scheduling_initialize(void);
extern void tm_preemptive_scheduling_initialize(void);
extern void tm_interrupt_processing_initialize(void);
extern void tm_interrupt_preemption_processing_initialize(void);
extern void tm_message_processing_initialize(void);
extern void tm_synchronization_processing_initialize(void);
extern void tm_memory_allocation_initialize(void);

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

/* Test initialization functions */
typedef void (*test_init_fn)(void);
static test_init_fn test_functions[] = {
    tm_basic_processing_initialize,
    tm_cooperative_scheduling_initialize,
    tm_preemptive_scheduling_initialize,
    tm_interrupt_processing_initialize,
    tm_interrupt_preemption_processing_initialize,
    tm_message_processing_initialize,
    tm_synchronization_processing_initialize,
    tm_memory_allocation_initialize
};

#define NUM_TESTS 8

/* Forward declaration */
static void run_single_test(int index);

/* Global test state */
static volatile int current_test = -1;
static volatile int test_complete = 0;

/* Wrapper to run a single test */
static void tm_test_wrapper(void *param)
{
    int index = (int)(unsigned long)param;
    current_test = index;
    test_complete = 0;

    uart_printf("\n[%d/%d] %s\n", index + 1, NUM_TESTS, test_names[index]);

    /* Run the test initialization - this will start the scheduler */
    test_functions[index]();

    /* Should not reach here unless test finishes */
    test_complete = 1;
}

/* Main entry for all-in-one test */
void tm_all_tests_main(void)
{
    uart_puts("\n========================================\n");
    uart_puts("  Thread-Metric All Tests\n");
    uart_printf("  Duration per test: %d seconds\n", tm_test_duration);
    uart_printf("  Cycles per test: %d\n", tm_test_cycles);
    uart_puts("========================================\n");

    for (int i = 0; i < NUM_TESTS; i++) {
        uart_printf("\n>>> Starting test %d/%d: %s <<<\n",
                    i + 1, NUM_TESTS, test_names[i]);

        /* Reset FreeRTOS state for each test */
        vTaskDelete(NULL);  /* This won't work directly... */

        /* Run the test */
        test_functions[i]();

        /* Small delay between tests */
        for (volatile int j = 0; j < 1000000; j++);
    }

    uart_puts("\n========================================\n");
    uart_puts("  All Thread-Metric Tests Complete!\n");
    uart_puts("========================================\n");
}

/* Alternative: Sequential runner using system reset */
void tm_run_all_sequential(void)
{
    static int test_index = 0;

    if (test_index < NUM_TESTS) {
        uart_printf("\n[%d/%d] %s\n", test_index + 1, NUM_TESTS,
                    test_names[test_index]);

        /* Run current test */
        test_functions[test_index]();
    }

    /* If we get here, test finished */
    test_index++;
    if (test_index >= NUM_TESTS) {
        uart_puts("\n========================================\n");
        uart_puts("  All Thread-Metric Tests Complete!\n");
        uart_puts("========================================\n");
        for (;;)
            __asm volatile("wfi");
    }
}
