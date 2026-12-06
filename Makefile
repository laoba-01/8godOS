# 来源声明 —— 详见 docs/AI-使用记录.md
#   队员编写: M1 的初始版本、M4 的构建目标。
#   AI 生成: 2026-09-14/09-15(M5 的 vga.o 规则)、2026-09-17(M6 的 isr.o / idt.o 规则与链接项)、
#            2026-10-12(M7 的 irq.o 规则与链接项)、2026-10-20(M7 Task 4 的 pic.o、
#            Task 5 的 keyboard.o)、2026-11-01(M8 Task 1 的 mb2.o / pmm.o)、
#            2026-11-07(M8 Task 3 的 vm.o 规则与链接项; Task 5 的 idt.o/vm.o 依赖;
#            Task 6 的 heap.o 规则与链接项)、
#            2026-11-21(M9 Task 1 的 pit.o / timer.o 规则与链接项;
#            Task 2 的 sched.o / switch.o 规则与链接项;
#            Task 3 的 irq.o / timer.o 对 sched.h 依赖)。

AS := nasm
CC := gcc
LD := ld
QEMU := qemu-system-x86_64
GRUB_MKRESCUE := grub-mkrescue

BUILD_DIR := build
ISO_DIR := $(BUILD_DIR)/iso
KERNEL := $(BUILD_DIR)/kernel.elf
ISO := $(BUILD_DIR)/os.iso

ASFLAGS := -f elf64
CFLAGS := -ffreestanding -fno-stack-protector -fno-pie -no-pie -m64 \
          -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mcmodel=large \
          -Wall -Wextra -O2
LDFLAGS := -nostdlib -z max-page-size=0x1000 -T src/linker.ld

# 用户程序: 与内核一样关 red zone/SSE/stack protector; -Isrc 找 syscall_abi.h。
USER_CFLAGS := -ffreestanding -fno-stack-protector -fno-pie -no-pie -m64 \
               -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mcmodel=large \
               -fno-common -fno-asynchronous-unwind-tables -fno-unwind-tables \
               -Wall -Wextra -O2 -Isrc

.PHONY: all clean run iso

all: $(ISO)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/boot.o: src/boot.asm | $(BUILD_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/kernel.o: src/kernel.c src/vga.h src/idt.h src/gdt.h src/syscall.h src/pmm.h src/vm.h src/heap.h src/pic.h src/keyboard.h src/timer.h src/sched.h src/usermode.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/vga.o: src/vga.c src/vga.h src/io.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/hello.o: user/hello.c src/syscall_abi.h user/user.ld | $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hello.elf: $(BUILD_DIR)/hello.o user/user.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T user/user.ld -o $@ $<

$(BUILD_DIR)/hello.bin: $(BUILD_DIR)/hello.elf
	objcopy -O binary $< $@

$(BUILD_DIR)/hello_blob.o: $(BUILD_DIR)/hello.bin
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 $< $@
	objcopy --add-section .note.GNU-stack=/dev/null \
	        --set-section-flags .note.GNU-stack=noload,readonly $@

$(BUILD_DIR)/crash.o: user/crash.c src/syscall_abi.h user/user.ld | $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/crash.elf: $(BUILD_DIR)/crash.o user/user.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T user/user.ld -o $@ $<

$(BUILD_DIR)/crash.bin: $(BUILD_DIR)/crash.elf
	objcopy -O binary $< $@

$(BUILD_DIR)/crash_blob.o: $(BUILD_DIR)/crash.bin
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 $< $@
	objcopy --add-section .note.GNU-stack=/dev/null \
	        --set-section-flags .note.GNU-stack=noload,readonly $@

$(BUILD_DIR)/probe.o: user/probe.c src/syscall_abi.h user/user.ld | $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe.elf: $(BUILD_DIR)/probe.o user/user.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T user/user.ld -o $@ $<

$(BUILD_DIR)/probe.bin: $(BUILD_DIR)/probe.elf
	objcopy -O binary $< $@

$(BUILD_DIR)/probe_blob.o: $(BUILD_DIR)/probe.bin
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 $< $@
	objcopy --add-section .note.GNU-stack=/dev/null \
	        --set-section-flags .note.GNU-stack=noload,readonly $@

$(BUILD_DIR)/isr.o: src/isr.asm | $(BUILD_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/idt.o: src/idt.c src/idt.h src/irq.h src/vga.h src/vm.h src/syscall.h src/sched.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/syscall.o: src/syscall.c src/syscall.h src/syscall_abi.h src/idt.h src/vm.h src/sched.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/gdt.o: src/gdt.c src/gdt.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/irq.o: src/irq.c src/irq.h src/idt.h src/pic.h src/sched.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/pic.o: src/pic.c src/pic.h src/io.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/keyboard.o: src/keyboard.c src/keyboard.h src/irq.h src/io.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/mb2.o: src/mb2.c src/mb2.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/pmm.o: src/pmm.c src/pmm.h src/mb2.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/vm.o: src/vm.c src/vm.h src/idt.h src/pmm.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/heap.o: src/heap.c src/heap.h src/vm.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/pit.o: src/pit.c src/pit.h src/io.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/timer.o: src/timer.c src/timer.h src/pit.h src/irq.h src/pic.h src/sched.h src/vga.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/sched.o: src/sched.c src/sched.h src/heap.h src/timer.h src/vga.h src/vm.h src/gdt.h src/usermode.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/switch.o: src/switch.asm | $(BUILD_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/user_entry.o: src/user_entry.asm | $(BUILD_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/usermode.o: src/usermode.c src/usermode.h src/vga.h src/vm.h src/pmm.h src/sched.h src/timer.h src/syscall.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL): $(BUILD_DIR)/boot.o $(BUILD_DIR)/kernel.o $(BUILD_DIR)/vga.o \
           $(BUILD_DIR)/isr.o $(BUILD_DIR)/idt.o $(BUILD_DIR)/gdt.o $(BUILD_DIR)/irq.o \
           $(BUILD_DIR)/pic.o $(BUILD_DIR)/keyboard.o \
           $(BUILD_DIR)/mb2.o $(BUILD_DIR)/pmm.o $(BUILD_DIR)/vm.o \
           $(BUILD_DIR)/heap.o $(BUILD_DIR)/pit.o $(BUILD_DIR)/timer.o \
           $(BUILD_DIR)/sched.o $(BUILD_DIR)/switch.o \
           $(BUILD_DIR)/syscall.o $(BUILD_DIR)/usermode.o $(BUILD_DIR)/user_entry.o \
           $(BUILD_DIR)/hello_blob.o $(BUILD_DIR)/probe_blob.o \
           $(BUILD_DIR)/crash_blob.o src/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(BUILD_DIR)/boot.o $(BUILD_DIR)/kernel.o \
	      $(BUILD_DIR)/vga.o $(BUILD_DIR)/isr.o $(BUILD_DIR)/idt.o \
	      $(BUILD_DIR)/gdt.o $(BUILD_DIR)/irq.o $(BUILD_DIR)/pic.o \
	      $(BUILD_DIR)/keyboard.o \
	      $(BUILD_DIR)/mb2.o $(BUILD_DIR)/pmm.o $(BUILD_DIR)/vm.o \
	      $(BUILD_DIR)/heap.o $(BUILD_DIR)/pit.o $(BUILD_DIR)/timer.o \
	      $(BUILD_DIR)/sched.o $(BUILD_DIR)/switch.o \
	      $(BUILD_DIR)/syscall.o $(BUILD_DIR)/usermode.o $(BUILD_DIR)/user_entry.o \
	      $(BUILD_DIR)/hello_blob.o $(BUILD_DIR)/probe_blob.o \
	      $(BUILD_DIR)/crash_blob.o

iso: $(ISO)

$(ISO): $(KERNEL) grub/grub.cfg
	rm -rf $(ISO_DIR)
	mkdir -p $(ISO_DIR)/boot/grub
	cp $(KERNEL) $(ISO_DIR)/boot/kernel.elf
	cp grub/grub.cfg $(ISO_DIR)/boot/grub/grub.cfg
	$(GRUB_MKRESCUE) -o $@ $(ISO_DIR)

run: $(ISO)
	$(QEMU) -cdrom $(ISO)

clean:
	rm -rf $(BUILD_DIR)
