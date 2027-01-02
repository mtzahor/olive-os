# Olive Microkernel Makefile
# Cross-compiles freestanding x86_64 UEFI bootloader, higher-half microkernel,
# and Ring 3 root server using Homebrew LLVM/LLD on macOS (or native LLVM on Linux).

LLVM_PREFIX ?= $(shell if [ -d /opt/homebrew/opt/llvm/bin ]; then echo /opt/homebrew/opt/llvm/bin; elif [ -d /usr/local/opt/llvm/bin ]; then echo /usr/local/opt/llvm/bin; fi)
LLD_PREFIX  ?= $(shell if [ -d /opt/homebrew/opt/lld/bin ]; then echo /opt/homebrew/opt/lld/bin; elif [ -d /usr/local/opt/lld/bin ]; then echo /usr/local/opt/lld/bin; fi)

ifneq ($(LLVM_PREFIX),)
CC := $(LLVM_PREFIX)/clang
else
CC := clang
endif

ifneq ($(LLD_PREFIX),)
LD       := $(LLD_PREFIX)/ld.lld
LLD_LINK := $(LLD_PREFIX)/lld-link
else
LD       := ld.lld
LLD_LINK := lld-link
endif

QEMU ?= qemu-system-x86_64
OVMF_CODE ?= $(shell for p in \
	/opt/homebrew/share/qemu/edk2-x86_64-code.fd \
	/usr/local/share/qemu/edk2-x86_64-code.fd \
	/usr/share/OVMF/OVMF_CODE_4M.fd \
	/usr/share/OVMF/OVMF_CODE.fd \
	/usr/share/edk2/x64/OVMF_CODE.fd; do \
	[ -f "$$p" ] && echo "$$p" && break; done)

BUILD := build
GIT_COMMIT   := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo unknown)
GIT_DIRTY    := $(shell git status --porcelain 2>/dev/null | grep -q . && echo -dirty || true)
BUILD_COMMIT := $(GIT_COMMIT)$(GIT_DIRTY)
SYMBOLS_DIR  := symbols/$(BUILD_COMMIT)

EFI_OUT    := $(BUILD)/BOOTX64.EFI
KERNEL_OUT := $(BUILD)/kernel.elf
INIT_OUT   := $(BUILD)/init.elf
SHELL_OUT   := $(BUILD)/shell.elf
RAMFS_OUT   := $(BUILD)/ramfs.elf
DESKTOP_OUT := $(BUILD)/desktop.elf
APPS_OUT    := $(BUILD)/apps.elf
NETD_OUT    := $(BUILD)/netd.elf
IMAGE_OUT   := $(BUILD)/olive-esp.img

COMMON_INC := -Iinclude

EFI_CFLAGS := \
	--target=x86_64-unknown-windows \
	-std=c11 -O2 -Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-strict-aliasing \
	-mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-stack-arg-probe \
	-fshort-wchar \
	$(COMMON_INC) -Iboot

EFI_LDFLAGS := \
	/subsystem:efi_application \
	/entry:efi_main \
	/nodefaultlib \
	/dll \
	/machine:x64 \
	/Brepro

# Base x86_64 flags compatible with Intel N150 (Gracemont E-cores, no AVX-512)
KERNEL_CFLAGS := \
	--target=x86_64-unknown-none-elf \
	-std=c11 -O2 -g -Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-80387 \
	-mcmodel=kernel \
	-DOLIVE_BUILD_COMMIT=\"$(BUILD_COMMIT)\" \
	$(COMMON_INC) -Ikernel

KERNEL_ASFLAGS := \
	--target=x86_64-unknown-none-elf \
	-c -g \
	$(COMMON_INC) -Ikernel

KERNEL_LDFLAGS := \
	-nostdlib -z max-page-size=0x1000 -T kernel/linker.ld

USER_CFLAGS := \
	--target=x86_64-unknown-none-elf \
	-std=c11 -O2 -g -Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-mno-red-zone -mno-mmx -mno-sse -mno-sse2 \
	$(COMMON_INC) -Iuser

USER_ASFLAGS := \
	--target=x86_64-unknown-none-elf \
	-c -g

USER_LDFLAGS := \
	-nostdlib -z max-page-size=0x1000 -T user/linker.ld

KERNEL_C_SRCS := \
	kernel/kmain.c \
	kernel/lib/string.c \
	kernel/console/serial.c \
	kernel/console/fb.c \
	kernel/console/bootsplash.c \
	kernel/console/bootlog.c \
	kernel/console/kprintf.c \
	kernel/arch/x86_64/cpu.c \
	kernel/arch/x86_64/gdt.c \
	kernel/arch/x86_64/idt.c \
	kernel/arch/x86_64/syscall.c \
	kernel/mm/pmm.c \
	kernel/mm/vmm.c \
	kernel/mm/heap.c \
	kernel/acpi/acpi.c \
	kernel/acpi/apic.c \
	kernel/acpi/pm.c \
	kernel/pci/pci.c \
	kernel/gpu/intel_xe.c \
	kernel/gpu/intel_xe_bcs.c \
	kernel/gpu/intel_xe_rcs.c \
	kernel/audio/intel_hda.c \
	kernel/storage/blk.c \
	kernel/storage/fat32.c \
	kernel/storage/gpt.c \
	kernel/storage/ufs.c \
	kernel/storage/nvme.c \
	kernel/input/kbd.c \
	kernel/input/hid_parse.c \
	kernel/input/pointer.c \
	kernel/input/ps2.c \
	kernel/input/i2c_hid.c \
	kernel/usb/xhci.c \
	kernel/net/e1000.c \
	kernel/net/wifi_crypto.c \
	kernel/net/rtw89.c \
	kernel/net/rtw8851b_tables.c \
	kernel/net/rtw89_probe.c \
	kernel/time/timer.c \
	kernel/smp/smp.c \
	kernel/cap/cap.c \
	kernel/cap/ipc.c \
	kernel/cap/irq.c \
	kernel/proc/process.c \
	kernel/proc/elf_load.c \
	kernel/sched/thread.c \
	kernel/sched/sched.c \
	kernel/sys/syscalls.c

KERNEL_S_SRCS := \
	kernel/entry.S \
	kernel/arch/x86_64/isr.S \
	kernel/arch/x86_64/switch.S \
	kernel/arch/x86_64/syscall.S \
	kernel/smp/ap_trampoline.S

KERNEL_OBJS := \
	$(patsubst kernel/%.c,$(BUILD)/kernel/%.o,$(KERNEL_C_SRCS)) \
	$(patsubst kernel/%.S,$(BUILD)/kernel/%.S.o,$(KERNEL_S_SRCS))

USER_OBJS := \
	$(BUILD)/user/crt0.o \
	$(BUILD)/user/lib/acpi_user.o \
	$(BUILD)/user/init.o

SHELL_OBJS := \
	$(BUILD)/user/crt0.o \
	$(BUILD)/user/lib/acpi_user.o \
	$(BUILD)/user/lib/clipboard.o \
	$(BUILD)/user/lib/posix_sh.o \
	$(BUILD)/user/lib/posix_cmds.o \
	$(BUILD)/user/lib/posix_complete.o \
	$(BUILD)/user/lib/man_pages.o \
	$(BUILD)/user/lib/vi_editor.o \
	$(BUILD)/user/lib/occ.o \
	$(BUILD)/user/lib/occ_pp.o \
	$(BUILD)/user/lib/occ_codegen.o \
	$(BUILD)/user/shell.o

RAMFS_OBJS := \
	$(BUILD)/user/crt0.o \
	$(BUILD)/user/ramfs.o

DESKTOP_SRCS := \
	user/gui/gfx.c \
	user/gui/icons.c \
	user/gui/wp_codec.c \
	user/gui/bootsplash_ui.c \
	user/gui/app_host.c \
	user/gui/wm.c \
	user/gui/desktop_main.c

DESKTOP_OBJS := \
	$(BUILD)/user/crt0.o \
	$(BUILD)/user/lib/acpi_user.o \
	$(BUILD)/user/lib/clipboard.o \
	$(patsubst user/gui/%.c,$(BUILD)/user/gui/%.o,$(DESKTOP_SRCS))

APPS_SRCS := \
	user/apps/app_gfx.c \
	user/apps/apps_main.c \
	user/apps/app_terminal.c \
	user/apps/app_monitor.c \
	user/apps/app_files_notes.c \
	user/apps/app_calc.c \
	user/apps/app_browser.c \
	user/apps/app_appearance.c \
	user/apps/app_clock.c \
	user/apps/app_paint.c \
	user/apps/app_calendar.c \
	user/apps/app_converter.c \
	user/apps/app_games.c \
	user/apps/app_crashlab.c \
	user/apps/app_bench3d.c \
	user/apps/app_wifi.c \
	user/apps/app_installer.c

APPS_OBJS := \
	$(BUILD)/user/crt0.o \
	$(BUILD)/user/lib/acpi_user.o \
	$(BUILD)/user/lib/posix_sh.o \
	$(BUILD)/user/lib/posix_cmds.o \
	$(BUILD)/user/lib/posix_complete.o \
	$(BUILD)/user/lib/man_pages.o \
	$(BUILD)/user/lib/vi_editor.o \
	$(BUILD)/user/lib/occ.o \
	$(BUILD)/user/lib/occ_pp.o \
	$(BUILD)/user/lib/occ_codegen.o \
	$(BUILD)/user/lib/web_html.o \
	$(BUILD)/user/lib/web_css.o \
	$(BUILD)/user/lib/web_layout.o \
	$(BUILD)/user/lib/web_sec.o \
	$(BUILD)/user/lib/web_js.o \
	$(BUILD)/user/lib/web_js_dom.o \
	$(patsubst user/apps/%.c,$(BUILD)/user/apps/%.o,$(APPS_SRCS))

NETD_SRCS := \
	user/netd/crypto.c \
	user/netd/net_stack.c \
	user/netd/x509.c \
	user/netd/tls13.c \
	user/netd/http.c \
	user/netd/ssh.c \
	user/netd/netd_main.c

NETD_OBJS := \
	$(BUILD)/user/crt0.o \
	$(patsubst user/netd/%.c,$(BUILD)/user/netd/%.o,$(NETD_SRCS))

GUI_CFLAGS := $(subst -mno-sse -mno-sse2,,$(USER_CFLAGS)) -Iuser/gui
APPS_CFLAGS := $(subst -mno-sse -mno-sse2,,$(USER_CFLAGS)) -Iuser/apps -Iuser/gui
NETD_CFLAGS := $(subst -mno-sse -mno-sse2,,$(USER_CFLAGS)) -Iuser/netd

QEMU_AUDIODEV ?= $(if $(filter Darwin,$(shell uname -s)),coreaudio,none)

QEMU_FLAGS := \
	-machine q35,accel=tcg \
	-cpu qemu64,+apic,+x2apic \
	-smp 4 \
	-m 512M \
	-audiodev $(QEMU_AUDIODEV),id=snd0 \
	-device ich9-intel-hda,id=hda0 \
	-device hda-duplex,bus=hda0.0,audiodev=snd0 \
	-device qemu-xhci,id=xhci \
	-device usb-kbd,bus=xhci.0 \
	-device usb-mouse,bus=xhci.0 \
	-drive id=ufs0,if=none,format=raw,readonly=on,file.locking=off,file=$(IMAGE_OUT) \
	-device ufs,id=ufsc0 \
	-device ufs-lu,bus=ufsc0,drive=ufs0,lun=0 \
	-drive id=nvme0,if=none,format=raw,readonly=on,file.locking=off,file=$(IMAGE_OUT) \
	-device nvme,drive=nvme0,serial=OLIVENVME01 \
	-drive id=usb0,if=none,format=raw,readonly=on,file.locking=off,file=$(IMAGE_OUT) \
	-device usb-storage,bus=xhci.0,drive=usb0 \
	-netdev user,id=net0 \
	-device e1000e,netdev=net0 \
	-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
	-drive format=raw,file=$(IMAGE_OUT) \
	-no-reboot

.PHONY: all clean clean-symbols run run-headless test bootlog-test installer-test shots info fetch-fw fuzz fault-test security-audit tls-test ssh-test acpi-test time-test web-test shell-test clip-test commit-stamp

all: $(IMAGE_OUT)

info:
	@echo "CC:        $(CC)"
	@echo "LD:        $(LD)"
	@echo "LLD_LINK:  $(LLD_LINK)"
	@echo "QEMU:      $(QEMU)"
	@echo "OVMF_CODE: $(OVMF_CODE)"

$(BUILD)/boot/boot.obj: boot/boot.c boot/uefi.h boot/elf.h include/olive/bootinfo.h include/olive/bootlog.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(EFI_CFLAGS) -c $< -o $@

$(EFI_OUT): $(BUILD)/boot/boot.obj
	@mkdir -p $(dir $@)
	$(LLD_LINK) $(EFI_LDFLAGS) /out:$@ $<

$(BUILD)/build_commit.stamp: commit-stamp
	@mkdir -p $(dir $@)
	@if [ ! -f $@ ] || [ "$$(cat $@ 2>/dev/null)" != "$(BUILD_COMMIT)" ]; then printf '%s' "$(BUILD_COMMIT)" > $@; fi

$(BUILD)/kernel/kmain.o: $(BUILD)/build_commit.stamp
$(BUILD)/kernel/arch/x86_64/idt.o: $(BUILD)/build_commit.stamp
$(BUILD)/kernel/console/bootlog.o: $(BUILD)/build_commit.stamp

$(BUILD)/kernel/%.o: kernel/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/kernel/%.S.o: kernel/%.S
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_ASFLAGS) $< -o $@

$(KERNEL_OUT): $(KERNEL_OBJS) kernel/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(KERNEL_LDFLAGS) -o $@ $(KERNEL_OBJS)

$(BUILD)/user/init.o: user/init.c user/olive.h user/lib/acpi_user.h include/olive/acpi.h include/olive/ramfs.h include/olive/net.h include/olive/wm_proto.h include/olive/syscall.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/shell.o: user/shell.c user/olive.h user/lib/acpi_user.h user/lib/posix_sh.h user/lib/man_pages.h user/lib/vi_editor.h user/lib/occ.h include/olive/ramfs.h include/olive/syscall.h include/olive/time_tz.h include/olive/gpu.h include/olive/audio.h include/olive/storage.h include/olive/acpi.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(subst -mno-sse -mno-sse2,,$(USER_CFLAGS)) -c $< -o $@

$(BUILD)/user/lib/%.o: user/lib/%.c user/lib/acpi_user.h user/lib/posix_sh.h user/lib/man_pages.h user/lib/vi_editor.h user/lib/occ.h user/lib/web_engine.h user/lib/web_sec.h user/lib/web_js.h user/olive.h include/olive/ramfs.h include/olive/clipboard.h include/olive/acpi.h include/olive/syscall.h include/olive/time_tz.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/gui/%.o: user/gui/%.c user/gui/gui.h user/gui/icons.h user/gui/themes_data.h user/gui/fonts_aa.h include/olive/wm_proto.h include/olive/ramfs.h user/olive.h include/olive/syscall.h include/olive/time_tz.h include/olive/input.h include/olive/net.h include/olive/gpu.h include/olive/audio.h include/olive/storage.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(GUI_CFLAGS) -c $< -o $@

$(BUILD)/user/apps/%.o: user/apps/%.c user/apps/app_sdk.h user/lib/posix_sh.h user/lib/man_pages.h user/lib/vi_editor.h user/lib/occ.h user/gui/themes_data.h user/gui/fonts_aa.h include/olive/wm_proto.h include/olive/ramfs.h user/olive.h include/olive/syscall.h include/olive/time_tz.h include/olive/input.h include/olive/net.h include/olive/gpu.h include/olive/audio.h include/olive/storage.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(APPS_CFLAGS) -c $< -o $@

$(BUILD)/user/netd/%.o: user/netd/%.c user/netd/netd.h user/netd/trust_store.h user/olive.h include/olive/syscall.h include/olive/net.h include/olive/types.h
	@mkdir -p $(dir $@)
	$(CC) $(NETD_CFLAGS) -c $< -o $@

$(BUILD)/user/%.o: user/%.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/%.o: user/%.S
	@mkdir -p $(dir $@)
	$(CC) $(USER_ASFLAGS) $< -o $@

$(INIT_OUT): $(USER_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(USER_OBJS)

$(SHELL_OUT): $(SHELL_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(SHELL_OBJS)

$(RAMFS_OUT): $(RAMFS_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(RAMFS_OBJS)

$(DESKTOP_OUT): $(DESKTOP_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(DESKTOP_OBJS)

$(APPS_OUT): $(APPS_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(APPS_OBJS)

$(NETD_OUT): $(NETD_OBJS) user/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(NETD_OBJS)

RTW_FW := firmware/rtw8851b_fw.bin
WP_PAK := assets/wallpapers.pak

fetch-fw:
	@mkdir -p firmware
	curl -fL -o $(RTW_FW) https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/rtw89/rtw8851b_fw.bin

$(BUILD)/BUILDID.TXT: $(EFI_OUT) $(KERNEL_OUT) $(INIT_OUT) $(SHELL_OUT) $(RAMFS_OUT) $(DESKTOP_OUT) $(APPS_OUT) $(NETD_OUT) $(BUILD)/build_commit.stamp
	@python3 -c 'import hashlib, pathlib; b=pathlib.Path("$(BUILD)"); files=["BOOTX64.EFI","kernel.elf","init.elf","shell.elf","ramfs.elf","desktop.elf","apps.elf","netd.elf"]; lines=["commit=$(BUILD_COMMIT)"]; [lines.append(hashlib.sha256((b/f).read_bytes()).hexdigest()+"  "+f) for f in files]; (b/"BUILDID.TXT").write_text("\n".join(lines)+"\n", encoding="utf-8")'

$(IMAGE_OUT): $(EFI_OUT) $(KERNEL_OUT) $(INIT_OUT) $(SHELL_OUT) $(RAMFS_OUT) $(DESKTOP_OUT) $(APPS_OUT) $(NETD_OUT) $(BUILD)/BUILDID.TXT $(wildcard $(RTW_FW)) $(wildcard $(WP_PAK)) tools/mkimage.py
	python3 tools/mkimage.py -o $@ \
		EFI/BOOT/BOOTX64.EFI=$(EFI_OUT) \
		EFI/OLIVE/KERNEL.ELF=$(KERNEL_OUT) \
		EFI/OLIVE/INIT.ELF=$(INIT_OUT) \
		EFI/OLIVE/SHELL.ELF=$(SHELL_OUT) \
		EFI/OLIVE/RAMFS.ELF=$(RAMFS_OUT) \
		EFI/OLIVE/DESKTOP.ELF=$(DESKTOP_OUT) \
		EFI/OLIVE/APPS.ELF=$(APPS_OUT) \
		EFI/OLIVE/NETD.ELF=$(NETD_OUT) \
		EFI/OLIVE/BUILDID.TXT=$(BUILD)/BUILDID.TXT \
		README.TXT=README.md \
		$(if $(wildcard $(RTW_FW)),EFI/OLIVE/RTW8851B.BIN=$(RTW_FW),) \
		$(if $(wildcard $(WP_PAK)),EFI/OLIVE/WALLPAPR.PAK=$(WP_PAK),)
	@mkdir -p $(SYMBOLS_DIR)
	@cp -f $(EFI_OUT) $(KERNEL_OUT) $(INIT_OUT) $(SHELL_OUT) $(RAMFS_OUT) $(DESKTOP_OUT) $(APPS_OUT) $(NETD_OUT) $(BUILD)/BUILDID.TXT $(SYMBOLS_DIR)/
	@python3 -c 'import hashlib, pathlib; p=pathlib.Path("$(IMAGE_OUT)"); pathlib.Path("$(SYMBOLS_DIR)/IMAGE.SHA256").write_text(hashlib.sha256(p.read_bytes()).hexdigest()+"  olive-esp.img\n", encoding="utf-8")'
	@ln -sfn "$(BUILD_COMMIT)" symbols/latest

run: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	$(QEMU) $(QEMU_FLAGS) -serial stdio

run-headless: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	$(QEMU) $(subst -audiodev $(QEMU_AUDIODEV),-audiodev none,$(QEMU_FLAGS)) -display none -serial stdio

test: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/test_qemu.py --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

bootlog-test: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/test_bootlog.py --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

installer-test: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/test_installer.py --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

shots: all
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/screenshot_qemu.py --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

fuzz:
	python3 tools/run_fuzz.py --target $(or $(TARGET),all) --duration $(or $(DURATION),10)

fault-test: $(IMAGE_OUT)
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/fault_inject_qemu.py --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

tls-test:
	@mkdir -p $(BUILD)/tests
	sed 's|#include "../olive.h"|#include "olive.h"|' user/netd/tls13.c > $(BUILD)/tests/tls13_host.c
	sed 's|#include "../olive.h"|#include "olive.h"|' user/netd/http.c > $(BUILD)/tests/http_host.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/netd -Itests -Itests/fuzz/mocks \
		tests/test_tls_x509.c $(BUILD)/tests/tls13_host.c $(BUILD)/tests/http_host.c user/netd/x509.c user/netd/crypto.c \
		-o $(BUILD)/tests/test_tls_x509
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_tls_x509

acpi-test:
	@mkdir -p $(BUILD)/tests
	sed 's|#include "../olive.h"|#include "olive.h"|' user/lib/acpi_user.c > $(BUILD)/tests/acpi_user_host.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/lib -Itests/fuzz/mocks \
		tests/test_acpi_aml.c $(BUILD)/tests/acpi_user_host.c \
		-o $(BUILD)/tests/test_acpi_aml
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_acpi_aml

time-test:
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude tests/test_time_tz.c -o $(BUILD)/tests/test_time_tz
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_time_tz

web-test:
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/lib tests/test_web_engine.c user/lib/web_html.c user/lib/web_css.c user/lib/web_layout.c \
		user/lib/web_sec.c user/lib/web_js.c user/lib/web_js_dom.c \
		-o $(BUILD)/tests/test_web_engine
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_web_engine

shell-test:
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/lib -Itests/fuzz/mocks \
		tests/test_posix_complete.c user/lib/posix_sh.c user/lib/posix_cmds.c user/lib/posix_complete.c \
		user/lib/man_pages.c user/lib/vi_editor.c user/lib/occ.c user/lib/occ_pp.c user/lib/occ_codegen.c \
		-o $(BUILD)/tests/test_posix_complete
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_posix_complete

occ-test: $(IMAGE_OUT)
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/lib -Itests/fuzz/mocks \
		tests/test_occ.c user/lib/occ.c user/lib/occ_pp.c user/lib/occ_codegen.c \
		user/lib/posix_sh.c user/lib/posix_cmds.c user/lib/posix_complete.c \
		user/lib/man_pages.c user/lib/vi_editor.c \
		-o $(BUILD)/tests/test_occ
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_occ
	@if [ -z "$(OVMF_CODE)" ]; then echo "Error: OVMF_CODE firmware not found"; exit 1; fi
	python3 tools/test_occ_diff.py --occ $(BUILD)/tests/test_occ --cc $(CC) --ovmf $(OVMF_CODE) --image $(IMAGE_OUT)

ssh-test:
	@mkdir -p $(BUILD)/tests
	sed 's|#include "../olive.h"|#include "olive.h"|' user/netd/ssh.c > $(BUILD)/tests/ssh_host.c
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude -Iuser/netd -Itests/fuzz/mocks \
		tests/test_ssh.c $(BUILD)/tests/ssh_host.c user/netd/crypto.c \
		-o $(BUILD)/tests/test_ssh
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_ssh

clip-test:
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Iinclude tests/test_clipboard.c user/lib/clipboard.c -o $(BUILD)/tests/test_clipboard
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
		$(BUILD)/tests/test_clipboard

security-audit: $(IMAGE_OUT)
	python3 tools/security_audit.py --sarif $(BUILD)/security-audit.sarif

clean:
	rm -rf $(BUILD)

clean-symbols:
	rm -rf symbols
