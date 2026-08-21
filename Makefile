CROSS   := aarch64-linux-musl-
CC      := $(CROSS)gcc
AS      := $(CROSS)gcc
LD      := $(CROSS)ld
OBJCOPY := $(CROSS)objcopy

KERNEL  ?= /media/kylin/USR-DATA/xh/work/quancheng/FreeRTOS-Kernel
GIC_VERSION ?= 3
TIMER ?= 30

ifeq ($(GIC_VERSION),3)
PORT    := $(KERNEL)/portable/GCC/ARM_AARCH64_SRE
CFLAGS_EXTRA += -DGIC_VERSION=3
else ifeq ($(GIC_VERSION),2)
PORT    := $(KERNEL)/portable/GCC/ARM_AARCH64
CFLAGS_EXTRA += -DGIC_VERSION=2
else
$(error GIC_VERSION must be 2 or 3)
endif
HEAP    := $(KERNEL)/portable/MemMang

ifeq ($(TIMER),30)
CFLAGS_EXTRA += -DTIMER_PPI=30
else ifeq ($(TIMER),27)
CFLAGS_EXTRA += -DTIMER_PPI=27
else
$(error TIMER must be 27 or 30)
endif

MEM_BASE := 0x3f880000
RAM_ORIGIN = $(shell printf "0x%x" $$(( $(MEM_BASE) + 0x800000 )))

ifeq ($(KVMM),y)
CFLAGS_EXTRA += -DKVMM
endif

CFLAGS  := -mcpu=cortex-a72 -nostdlib -nostartfiles -ffreestanding \
            -O2 -Wall -Wextra -Wno-unused-parameter \
            -DGUEST -DQEMU \
            -I src \
            -I $(KERNEL)/include \
            -I $(PORT) \
            $(CFLAGS_EXTRA)

AFLAGS  := $(CFLAGS) -D__ASSEMBLY__

# FreeRTOS kernel sources
K_SRCS  := $(KERNEL)/tasks.c \
           $(KERNEL)/queue.c \
           $(KERNEL)/list.c \
           $(KERNEL)/timers.c \
           $(KERNEL)/event_groups.c \
           $(HEAP)/heap_4.c \
           $(PORT)/port.c

K_ASM   := $(PORT)/portASM.S

# BSP sources (Rhealstone benchmark)
B_SRCS  := src/main.c src/uart.c src/gic.c src/timer.c src/string.c
B_ASM   := src/startup.S src/vectors.S

# Thread-Metric sources
TM_PORT_SRCS := src/tm_port.c src/tm_main.c src/tm_report.c src/uart.c src/gic.c src/timer.c src/string.c
TM_BASIC     := src/basic_processing.c
TM_COOP      := src/cooperative_scheduling.c
TM_PREEMPT   := src/preemptive_scheduling.c
TM_IRQ       := src/interrupt_processing.c
TM_IRQ_PRE   := src/interrupt_preemption_processing.c
TM_MSG       := src/message_processing.c
TM_SYNC      := src/synchronization_processing.c
TM_MEM       := src/memory_allocation.c

TM_ALL_TESTS := $(TM_BASIC) $(TM_COOP) $(TM_PREEMPT) $(TM_IRQ) $(TM_IRQ_PRE) $(TM_MSG) $(TM_SYNC) $(TM_MEM)

OBJS    := $(patsubst %.c,build/%.o,$(notdir $(K_SRCS) $(B_SRCS))) \
           $(patsubst %.S,build/%.o,$(notdir $(K_ASM) $(B_ASM)))

TARGET  := freertos

all: $(TARGET).bin

build:
	mkdir -p build

# C compilation rules
build/tasks.o: $(KERNEL)/tasks.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/queue.o: $(KERNEL)/queue.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/list.o: $(KERNEL)/list.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/timers.o: $(KERNEL)/timers.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/event_groups.o: $(KERNEL)/event_groups.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/heap_4.o: $(HEAP)/heap_4.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/port.o: $(PORT)/port.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/portASM.o: $(PORT)/portASM.S | build
	$(AS) $(AFLAGS) -c $< -o $@

build/main.o: src/main.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/uart.o: src/uart.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/gic.o: src/gic.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/timer.o: src/timer.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/string.o: src/string.c | build
	$(CC) $(CFLAGS) -c $< -o $@
build/startup.o: src/startup.S | build
	$(AS) $(AFLAGS) -c $< -o $@
build/vectors.o: src/vectors.S | build
	$(AS) $(AFLAGS) -c $< -o $@

# Thread-Metric port/BSP sources
build/tm_port.o: src/tm_port.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@
build/tm_main.o: src/tm_main.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@
build/tm_report.o: src/tm_report.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

$(TARGET).elf: $(OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o $@ $(OBJS)

$(TARGET).bin: $(TARGET).elf
	$(OBJCOPY) -O binary $< $@
	@echo "=== Built: $@ ($$(stat -c%s $@) bytes) ==="

# Thread-Metric build rules
# Common objects for TM tests (excludes main.o, includes tm_main.o and tm_port.o)
TM_OBJS := $(patsubst %.c,build/%.o,$(notdir $(TM_PORT_SRCS))) \
           $(patsubst %.S,build/%.o,$(notdir $(B_ASM))) \
           $(patsubst %.c,build/%.o,$(notdir $(K_SRCS))) \
           $(patsubst %.S,build/%.o,$(notdir $(K_ASM)))

# Remove main.o (we use tm_main.o instead)
TM_OBJS := $(filter-out build/main.o,$(TM_OBJS))

# Thread-Metric specific CFLAGS
# TM_SEMIHOSTING: disable stdlib functions
# TM_TEST_CYCLES=1: run 1 cycle then stop
# TM_TEST_DURATION=N: seconds per test (default 30, the upstream default).
#   Override on the command line, e.g.  make tm_all_in_one TM_TEST_DURATION=5
TM_TEST_DURATION ?= 30
TM_CFLAGS := $(CFLAGS) -DTM_SEMIHOSTING -DTM_TEST_CYCLES=1 -DTM_TEST_DURATION=$(TM_TEST_DURATION)

# Combined benchmark CFLAGS
COMBINED_CFLAGS := $(CFLAGS) -DTM_SEMIHOSTING -DCOMBINED_BENCHMARK

# Individual test source -> object mappings
build/basic_processing.o: src/basic_processing.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/cooperative_scheduling.o: src/cooperative_scheduling.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/preemptive_scheduling.o: src/preemptive_scheduling.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/interrupt_processing.o: src/interrupt_processing.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/interrupt_preemption_processing.o: src/interrupt_preemption_processing.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/message_processing.o: src/message_processing.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/synchronization_processing.o: src/synchronization_processing.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

build/memory_allocation.o: src/memory_allocation.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

# Common TM link function
define tm_link_rule
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o tm_test.elf $^
	$(OBJCOPY) -O binary tm_test.elf tm_test.bin
	@echo "=== Built: tm_test.bin ($$(stat -c%s tm_test.bin) bytes) ==="
endef

# Convenience targets for each test
tm_basic: build/basic_processing.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_basic (Basic Single Thread Processing)"

tm_cooperative: build/cooperative_scheduling.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_cooperative (Cooperative Scheduling)"

tm_preemptive: build/preemptive_scheduling.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_preemptive (Preemptive Scheduling)"

tm_interrupt: build/interrupt_processing.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_interrupt (Interrupt Processing)"

tm_interrupt_preempt: build/interrupt_preemption_processing.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_interrupt_preempt (Interrupt Preemption)"

tm_message: build/message_processing.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_message (Message Processing)"

tm_sync: build/synchronization_processing.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_sync (Synchronization)"

tm_memory: build/memory_allocation.o $(TM_OBJS)
	$(tm_link_rule)
	@echo "Built: tm_memory (Memory Allocation)"

# Build all Thread-Metric tests
tm_all: tm_basic tm_cooperative tm_preemptive tm_interrupt tm_interrupt_preempt tm_message tm_sync tm_memory
	@echo "=== All Thread-Metric tests built ==="

# Combined benchmark (Rhealstone + Thread-Metric)
# Build objects with COMBINED_BENCHMARK flag
build/main_combined.o: src/main_combined.c | build
	$(CC) $(COMBINED_CFLAGS) -c $< -o $@

build/main_cb.o: src/main.c | build
	$(CC) $(COMBINED_CFLAGS) -c $< -o $@

build/tm_main_cb.o: src/tm_main.c | build
	$(CC) $(COMBINED_CFLAGS) -c $< -o $@

# Combined objects (with COMBINED_BENCHMARK defined)
COMBINED_OBJS := build/main_combined.o build/main_cb.o build/tm_port.o build/tm_main_cb.o \
                 build/tm_report.o build/uart.o build/gic.o build/timer.o build/string.o \
                 build/startup.o build/vectors.o build/tasks.o build/queue.o build/list.o \
                 build/timers.o build/event_groups.o build/heap_4.o build/port.o build/portASM.o

# Default: build combined with basic_processing test
combined: TEST=src/basic_processing.c
combined: build/basic_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined.elf $^
	$(OBJCOPY) -O binary combined.elf combined.bin
	@echo "=== Built: combined.bin (Rhealstone + Thread-Metric Basic) ==="

# Combined with specific Thread-Metric tests
combined_basic: TEST=src/basic_processing.c
combined_basic: build/basic_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_basic.elf $^
	$(OBJCOPY) -O binary combined_basic.elf combined_basic.bin
	@echo "=== Built: combined_basic.bin ==="

combined_cooperative: TEST=src/cooperative_scheduling.c
combined_cooperative: build/cooperative_scheduling.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_cooperative.elf $^
	$(OBJCOPY) -O binary combined_cooperative.elf combined_cooperative.bin
	@echo "=== Built: combined_cooperative.bin ==="

combined_preemptive: TEST=src/preemptive_scheduling.c
combined_preemptive: build/preemptive_scheduling.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_preemptive.elf $^
	$(OBJCOPY) -O binary combined_preemptive.elf combined_preemptive.bin
	@echo "=== Built: combined_preemptive.bin ==="

combined_interrupt: TEST=src/interrupt_processing.c
combined_interrupt: build/interrupt_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_interrupt.elf $^
	$(OBJCOPY) -O binary combined_interrupt.elf combined_interrupt.bin
	@echo "=== Built: combined_interrupt.bin ==="

combined_interrupt_preempt: TEST=src/interrupt_preemption_processing.c
combined_interrupt_preempt: build/interrupt_preemption_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_interrupt_preempt.elf $^
	$(OBJCOPY) -O binary combined_interrupt_preempt.elf combined_interrupt_preempt.bin
	@echo "=== Built: combined_interrupt_preempt.bin ==="

combined_message: TEST=src/message_processing.c
combined_message: build/message_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_message.elf $^
	$(OBJCOPY) -O binary combined_message.elf combined_message.bin
	@echo "=== Built: combined_message.bin ==="

combined_sync: TEST=src/synchronization_processing.c
combined_sync: build/synchronization_processing.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_sync.elf $^
	$(OBJCOPY) -O binary combined_sync.elf combined_sync.bin
	@echo "=== Built: combined_sync.bin ==="

combined_memory: TEST=src/memory_allocation.c
combined_memory: build/memory_allocation.o $(COMBINED_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o combined_memory.elf $^
	$(OBJCOPY) -O binary combined_memory.elf combined_memory.bin
	@echo "=== Built: combined_memory.bin ==="

# Build all combined variants
combined_all: combined_basic combined_cooperative combined_preemptive combined_interrupt combined_interrupt_preempt combined_message combined_sync combined_memory
	@echo "=== All combined benchmarks built ==="

# All-in-one: all 8 Thread-Metric tests in single binary
build/tm_all_in_one.o: src/tm_all_in_one.c | build
	$(CC) $(TM_CFLAGS) -c $< -o $@

tm_all_in_one: build/tm_all_in_one.o $(TM_OBJS)
	$(LD) -T freertos.lds --defsym=__ram_origin=$(RAM_ORIGIN) -o tm_all_in_one.elf $^
	$(OBJCOPY) -O binary tm_all_in_one.elf tm_all_in_one.bin
	@echo "=== Built: tm_all_in_one.bin (all 8 tests) ==="

clean:
	rm -rf build $(TARGET).elf $(TARGET).bin tm_test.elf tm_test.bin combined*.elf combined*.bin tm_all_in_one.elf tm_all_in_one.bin

.PHONY: all clean tm_basic tm_cooperative tm_preemptive tm_interrupt tm_interrupt_preempt tm_message tm_sync tm_memory tm_all \
        combined combined_basic combined_cooperative combined_preemptive combined_interrupt combined_interrupt_preempt combined_message combined_sync combined_memory combined_all \
        tm_all_in_one
