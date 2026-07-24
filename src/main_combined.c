/*
 * Combined entry point for Rhealstone + Thread-Metric benchmarks.
 *
 * Provides menu selection for AArch64 (QEMU/kvmm).
 */

#define COMBINED_BENCHMARK

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "uart.h"
#include "gic.h"
#include "timer.h"
#include "tm_api.h"

/* Rhealstone benchmark entry (defined in main.c) */
extern void rhealstone_main(void);

/* Thread-Metric test entry (defined in test source) */
extern void tm_main(void);

/* Menu timeout (seconds) */
#define MENU_TIMEOUT 10

static void print_menu(void)
{
    uart_puts("\n========================================\n");
    uart_puts("  FreeRTOS Benchmark Suite\n");
    uart_puts("========================================\n");
    uart_puts("  1. Rhealstone Benchmark\n");
    uart_puts("  2. Thread-Metric Benchmark\n");
    uart_puts("========================================\n");
    uart_printf("  Select (1-2), auto-select in %ds: ", MENU_TIMEOUT);
}

static int wait_for_input(void)
{
    /* Simple polling-based input with timeout */
    uint64_t start, now, freq;
    int c;

    /* Read counter frequency */
    __asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm volatile("mrs %0, cntvct_el0" : "=r"(start));

    for (;;) {
        /* Check for UART input (PL011 UARTFR RXFE bit) */
        volatile uint32_t *uartfr = (volatile uint32_t *)(0x09000000UL + 0x018);
        volatile uint32_t *uartdr = (volatile uint32_t *)(0x09000000UL + 0x000);

        if (!(*uartfr & (1 << 4))) { /* RXFE = 0 means data available */
            c = (char)(*uartdr & 0xFF);
            /* Echo character */
            uart_putc((char)c);
            uart_putc('\n');
            return c;
        }

        /* Check timeout */
        __asm volatile("mrs %0, cntvct_el0" : "=r"(now));
        if ((now - start) / freq >= MENU_TIMEOUT) {
            uart_puts("\n[Timeout]\n");
            return 0;
        }

        /* Brief pause to avoid busy-waiting */
        __asm volatile("wfi");
    }
}

void main(void)
{
    int choice;

    uart_init();
    uart_puts("\n[FreeRTOS] Combined Benchmark Suite\n");

    timer_init();
    gic_init();

    print_menu();
    choice = wait_for_input();

    switch (choice) {
    case '1':
        uart_puts("\n>>> Starting Rhealstone Benchmark <<<\n\n");
        rhealstone_main();
        break;

    case '2':
        uart_puts("\n>>> Starting Thread-Metric Benchmark <<<\n\n");
        tm_main();
        break;

    default:
        uart_printf("\n>>> Invalid choice '%c', running Rhealstone <<<\n\n",
                    choice ? choice : '0');
        rhealstone_main();
        break;
    }

    /* Should never reach here */
    for (;;)
        __asm volatile("wfi");
}

/* Hooks & stubs required by FreeRTOS */

void vAssertCalled(const char *file, int line)
{
    uart_printf("[ASSERT] %s:%d\n", file, line);
    for (;;)
        __asm volatile("wfi");
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    uart_printf("[FreeRTOS] Stack overflow: %s\n", pcTaskName);
    for (;;)
        __asm volatile("wfi");
}

/* Stub malloc/free for combined mode */
void *malloc(size_t size) { (void)size; return 0; }
void free(void *ptr) { (void)ptr; }
