/*
 * Entry point for Thread-Metric benchmarks on AArch64.
 *
 * Initializes hardware (UART, GIC, Timer) and calls tm_main()
 * which is defined by each individual test source file.
 */

#ifndef COMBINED_BENCHMARK

#include "FreeRTOS.h"
#include "task.h"
#include "uart.h"
#include "gic.h"
#include "timer.h"

/* Forward declaration - defined by each test source */
extern void tm_main(void);

/* Early debug: write directly to UART */
static void early_putc(char c)
{
    volatile uint32_t *uartdr = (volatile uint32_t *)0x09000000UL;
    volatile uint32_t *uartfr = (volatile uint32_t *)(0x09000000UL + 0x018);
    while (*uartfr & (1 << 5))  /* TXFF */
        ;
    *uartdr = (uint32_t)c;
}

static void early_puts(const char *s)
{
    while (*s) {
        if (*s == '\n')
            early_putc('\r');
        early_putc(*s++);
    }
}

void main(void)
{
    early_puts("[BOOT] main() entered\n");

    uart_init();
    early_puts("[BOOT] uart_init done\n");

    uart_puts("\n[FreeRTOS] Thread-Metric Benchmark Suite\n");

    timer_init();
    early_puts("[BOOT] timer_init done\n");

    gic_init();
    early_puts("[BOOT] gic_init done\n");

    /* tm_main() calls tm_initialize() which starts the scheduler.
     * It does not return.
     */
    early_puts("[BOOT] calling tm_main()\n");
    tm_main();

    /* Should never reach here */
    early_puts("[BOOT] ERROR: tm_main() returned!\n");
    for (;;)
        __asm volatile ("wfi");
}

/* Hooks & stubs required by FreeRTOS */

void vAssertCalled(const char *file, int line)
{
    uart_printf("[ASSERT] %s:%d\n", file, line);
    for (;;)
        __asm volatile ("wfi");
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    uart_printf("[FreeRTOS] Stack overflow: %s\n", pcTaskName);
    for (;;)
        __asm volatile ("wfi");
}

#endif /* !COMBINED_BENCHMARK */
