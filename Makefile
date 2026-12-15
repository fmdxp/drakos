#
# drakos - An x64 UEFI gaming OS inspired by the architecture and user experience of modern consoles.
# Copyright (C) 2026 fmdxp
# 
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
# 
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
# 
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#


## Compilers ##

CROSS_COMPILE ?= x86_64-elf-
CXX = $(CROSS_COMPILE)g++
LD  = $(CROSS_COMPILE)ld
LIMINE ?= limine
LIMINE_CONF ?= limine.conf


## Dirs ##

LIMINE_DIR ?= $(shell data_dir=`$(LIMINE) --print-datadir 2>/dev/null`; \
	if test -n "$$data_dir" && test -f "$$data_dir/BOOTX64.EFI"; then echo "$$data_dir"; \
	else limine_path=`command -v $(LIMINE)`; prefix=`dirname "$$(dirname "$$limine_path")"`; \
		candidate="$$prefix/share/limine"; \
		if test -f "$$candidate/BOOTX64.EFI"; then echo "$$candidate"; fi; fi)

KERNEL 		= iso_root/kernel.elf
ISO			= drakos.iso
BUILD 		= build

USB_IMG		= usb_stick.img
DISK_IMG	= disk.img
NVME_IMG	= nvme.img

USB_IMG_SIZE 	= 64M
DISK_IMG_SIZE 	= 512M
NVME_IMG_SIZE 	= 64M


SRCS_CPP = $(shell find src -name "*.cpp")
SRCS_ASM = $(shell find src -name "*.S")
OBJS = $(patsubst %.cpp, $(BUILD)/%.o, $(notdir $(SRCS_CPP))) \
       $(patsubst %.S, $(BUILD)/%.o, $(notdir $(SRCS_ASM)))
FONT_OBJ = $(BUILD)/font.o
vpath %.cpp $(sort $(dir $(SRCS_CPP)))
vpath %.S $(sort $(dir $(SRCS_ASM)))



## Flags ##

CXXFLAGS = 	-std=c++20 -O0 -fno-inline -Wall -Wextra \
			-ffreestanding \
			-fno-exceptions \
			-fno-rtti \
			-mno-red-zone \
			-mcmodel=kernel \
			-mgeneral-regs-only \
			-fstack-protector-strong \
			-fno-pic \
			-nostdlib \
			-Isrc \
			-Iinclude \
			-Iinclude/drivers \
			-Iinclude/kernel \
			-Iinclude/memory \
			-Iinclude/fs \
			-Iinclude/usb \
			-Iinclude/input \
			-Iinclude/drk \
			-g

LDFLAGS	=	-T linker.ld -nostdlib


## Targets ##

.PHONY: all clean run debug images test-initcalls test-font test-pmm test-vmm test-heap test-handles test-vm-regions test-ssm test-user-stack test-ipc qemu-test-address-space qemu-test-userspace qemu-test-userspace-failures qemu-test-userspace-default qemu-test-ssm-required-failure qemu-test-ipc qemu-test-ipc-userspace qemu-test-shared-memory

all: $(ISO) build_userspace

$(BUILD)/%.o: %.cpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -include include/kernel/stack.hpp -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@


$(BUILD)/font.o: src/fonts/Lat2-Terminus16.psf
	@mkdir -p $(BUILD)
	objcopy -O elf64-x86-64 -B i386 -I binary $< $@

$(KERNEL): $(OBJS) $(FONT_OBJ) linker.ld
	@mkdir -p iso_root
	$(LD) $(LDFLAGS) $(OBJS) $(FONT_OBJ) -o $(KERNEL)


$(ISO): $(KERNEL) $(LIMINE_CONF)
	@mkdir -p iso_root/EFI/BOOT
	cp $(LIMINE_DIR)/BOOTX64.EFI iso_root/EFI/BOOT/
	cp $(LIMINE_CONF) iso_root/limine.conf
	cp $(LIMINE_DIR)/limine-uefi-cd.bin iso_root/
	xorriso -as mkisofs -R -r -J -V "DRAKOS" \
		--efi-boot limine-uefi-cd.bin -efi-boot-part --efi-boot-image \
		iso_root -o $(ISO)


images: $(USB_IMG) $(DISK_IMG) $(NVME_IMG)
	@true

$(USB_IMG):
	@echo "[drakos] Creating USB image..."
	fallocate -l $(USB_IMG_SIZE) $@ || dd if=/dev/zero of=$@ bs=1M count=64
	mkfs.fat -F 32 $@
	chmod 666 $@
	@echo "This is the USB stick!" > build/USB.TXT
	mcopy -o -i $@ build/USB.TXT ::/USB.TXT
	@rm -f build/USB.TXT

$(DISK_IMG): build_userspace
	@echo "[drakos] Creating DISK image..."
	rm -f $@
	fallocate -l $(DISK_IMG_SIZE) $@ || dd if=/dev/zero of=$@ bs=1M count=512
	mkfs.fat -F 32 $@
	chmod 666 $@
	@echo "Hello from drakos VFS!" > build/HELLO.TXT
	mcopy -o -i $@ build/HELLO.TXT ::/HELLO.TXT
	mcopy -o -i $@ userspace/ssm.elf ::/ssm.elf
	mcopy -o -i $@ userspace/dia.elf ::/dia.elf
	mcopy -o -i $@ userspace/chi.elf ::/chi.elf
	mcopy -o -i $@ userspace/ret.elf ::/ret.elf
	mcopy -o -i $@ userspace/bas.elf ::/bas.elf
	mcopy -o -i $@ userspace/ssm/services.cfg ::/ssm.cfg
	@rm -f build/HELLO.TXT
	@echo "[drakos] Copying Intel BT Firmware..."
	@find /usr/lib/firmware/intel -name "ibt-*.sfi.zst" ! -name "*-iml*" ! -name "*-pci*" ! -name "*-usb*" -exec bash -c 'for f; do base=$$(basename "$$f" .sfi.zst); short=$${base#ibt-}; short=$${short//-/}; short=$${short:0:8}; zstd -d -c -f -q "$$f" > "build/$$short.SFI"; mcopy -o -i $@ "build/$$short.SFI" ::/; done' _ {} + || true


# NVMe image: always recreated fresh whenever hello.drk changes
$(NVME_IMG): userspace/hello.drk
	@echo "[drakos] Creating NVMe image..."
	fallocate -l $(NVME_IMG_SIZE) $@ || dd if=/dev/zero of=$@ bs=1M count=64
	mkfs.fat -F 32 $@
	chmod 666 $@
	mcopy -o -i $@ userspace/hello.drk ::/hello.drk
	@sync
	@echo "[drakos] NVMe seeded with hello.drk"

.PHONY: FORCE build_userspace clean_userspace

build_userspace:
	@$(MAKE) -C userspace --no-print-directory

userspace/hello.drk: FORCE
	@$(MAKE) -C userspace --no-print-directory

seed_disk: images
	@echo "[drakos] All disks ready."



clean_userspace:
	@$(MAKE) -C userspace clean --no-print-directory

clean: clean_userspace
	rm -rf $(BUILD) $(ISO) iso_root $(USB_IMG) $(DISK_IMG) $(NVME_IMG)


run: $(ISO) seed_disk
	@sudo chmod 666 $(DISK_IMG) $(USB_IMG) $(NVME_IMG) 2>/dev/null || true
	qemu-system-x86_64 -cpu max -bios /usr/share/ovmf/OVMF.fd -cdrom drakos.iso -m 256M -serial stdio \
        -device qemu-xhci,id=xhci \
        -device usb-host,bus=xhci.0,vendorid=0x054c,productid=0x0ce6 \
        -device usb-host,bus=xhci.0,vendorid=0x8087,productid=0x0026 \
        -device usb-kbd,bus=xhci.0 \
        -drive id=usbdisk,file=usb_stick.img,if=none,format=raw,file.locking=off \
        -device usb-storage,bus=xhci.0,drive=usbdisk \
        -drive id=disk,file=disk.img,if=none,format=raw,file.locking=off \
        -device ahci,id=ahci \
        -device ide-hd,drive=disk,bus=ahci.0 \
        -drive id=nvme0,file=nvme.img,if=none,format=raw,file.locking=off \
        -device nvme,serial=NVME1234,drive=nvme0


qemu-test-address-space: $(ISO)
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-as-test.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=address-space/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-AS-TEST --efi-boot limine-uefi-cd.bin -efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	truncate -s 32M "$$test_root/disk.img"; \
	set +e; timeout 25s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU exited unexpectedly: $$qemu_status"; exit 1; fi; \
	cat "$$test_root/serial.log"; \
	grep -q 'initial user thread ring3 execution: PASS' "$$test_root/serial.log"; \
	grep -q 'user launch thread retirement: PASS' "$$test_root/serial.log"; \
	grep -q 'user launch arguments and environment: PASS' "$$test_root/serial.log"; \
	grep -q 'process exit status zero: PASS' "$$test_root/serial.log"; \
	grep -q 'process-wide concurrent SMP exit: PASS' "$$test_root/serial.log"; \
	grep -q 'unrelated process continued after exit: PASS' "$$test_root/serial.log"; \
	grep -q 'implicit process exit status defaults to zero: PASS' "$$test_root/serial.log"; \
	grep -q 'process exit semantics: PASS' "$$test_root/serial.log"; \
	grep -q 'process wait blocked parent threads: PASS' "$$test_root/serial.log"; \
	grep -q 'process wait concurrent single reap and status: PASS' "$$test_root/serial.log"; \
	grep -q 'process wait/reap SMP runtime: PASS' "$$test_root/serial.log"; \
	grep -q 'process wait-any concurrent child exits and reap: PASS' "$$test_root/serial.log"; \
	grep -q 'parent exit orphaned live child safely: PASS' "$$test_root/serial.log"; \
	grep -q 'controlled termination stopped all child threads: PASS' "$$test_root/serial.log"; \
	grep -q 'controlled termination waitpid status and reap: PASS' "$$test_root/serial.log"; \
	grep -q 'controlled process termination SMP runtime: PASS' "$$test_root/serial.log"; \
	grep -q 'address-space BSP-active remote destroy guard: PASS' "$$test_root/serial.log"; \
	grep -q 'individual user-thread stack released while process active: PASS' "$$test_root/serial.log"; \
	grep -q 'process/thread deferred cleanup order: PASS' "$$test_root/serial.log"; \
	test "$$(grep -c 'user launch rollback stage: PASS' "$$test_root/serial.log")" -eq 9; \
	grep -q 'address-space test: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP scheduler CPU initialization: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP concurrent kernel threads: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP thread migration: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP shared address-space execution: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP AP syscall progress: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP concurrent process teardown: PASS' "$$test_root/serial.log"; \
	grep -q 'SMP independent address spaces: PASS' "$$test_root/serial.log"

qemu-test-userspace: $(ISO) build_userspace
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-user-test.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=userspace/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-USER-TEST --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	mcopy -i "$$test_root/disk.img" userspace/ssm.elf ::/ssm.elf; \
	mcopy -i "$$test_root/disk.img" userspace/dia.elf ::/dia.elf; \
	mcopy -i "$$test_root/disk.img" userspace/chi.elf ::/chi.elf; \
	mcopy -i "$$test_root/disk.img" userspace/ret.elf ::/ret.elf; \
	mcopy -i "$$test_root/disk.img" userspace/bas.elf ::/bas.elf; \
	mcopy -i "$$test_root/disk.img" userspace/ssm/services-test.cfg ::/ssm.cfg; \
	echo 'not an ELF executable' > "$$test_root/bad.elf"; \
	mcopy -i "$$test_root/disk.img" "$$test_root/bad.elf" ::/bad.elf; \
	set +e; timeout 12s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU userspace smoke exited unexpectedly: $$qemu_status"; exit 1; fi; \
	grep -q 'SMP: all reported CPUs online' "$$test_root/serial.log"; \
	grep -q 'initial userspace: SSM process published' "$$test_root/serial.log"; \
	grep -q 'SSM_RING3_STARTED' "$$test_root/serial.log"; \
	grep -q 'SSM_RUNTIME_READY' "$$test_root/serial.log"; \
	grep -q 'SSM_EXECUTABLE_MISSING id=missing' "$$test_root/serial.log"; \
	grep -q 'SSM_SPAWN_FAILED id=broken status=-8' "$$test_root/serial.log"; \
	grep -q 'SSM_RESTART id=retry attempt=1' "$$test_root/serial.log"; \
	test "$$(grep -c 'SSM_EXIT id=retry status=7' "$$test_root/serial.log")" -eq 2; \
	grep -q 'SSM_RESTART id=diag attempt=1' "$$test_root/serial.log"; \
	grep -q 'RING3_DIAG_EXECUTED' "$$test_root/serial.log"; \
	grep -q 'DEPENDENT_SERVICE_EXECUTED' "$$test_root/serial.log"; \
	child_line=$$(grep -n 'SSM_STOP id=child ' "$$test_root/serial.log" | cut -d: -f1); \
	base_line=$$(grep -n 'SSM_STOP id=base ' "$$test_root/serial.log" | cut -d: -f1); \
	test "$$child_line" -lt "$$base_line"; \
	grep -q 'SSM_SHUTDOWN_DONE' "$$test_root/serial.log"; \
	grep -q 'SSM_ALL_SERVICES_STOPPED' "$$test_root/serial.log"; \
	! grep -q 'SSM_RESTART id=child' "$$test_root/serial.log"; \
	! grep -q 'SSM_RESTART id=base' "$$test_root/serial.log"; \
	test "$$(grep -c 'SSM_SHUTDOWN_BEGIN' "$$test_root/serial.log")" -eq 1; \
	grep -E 'initial userspace: SSM process published|SSM_RING3_STARTED|SSM_CONFIG_VALID|SSM_RUNNING id=|SSM_EXIT id=|SSM_RESTART id=|SSM_STOP id=|SSM_ALL_SERVICES_STOPPED' "$$test_root/serial.log"; \
	echo 'Initial userspace and SSM runtime QEMU test: PASS'

qemu-test-userspace-failures: $(ISO)
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-user-failures.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	echo 'not an ELF executable' > "$$test_root/bad.elf"; \
	mcopy -i "$$test_root/disk.img" "$$test_root/bad.elf" ::/bad.elf; \
	for mode in missing invalid; do \
	  sed "s/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=userspace-$$mode/" limine.conf > "$$test_root/root/limine.conf"; \
	  xorriso -as mkisofs -R -r -J -V DRAKOS-USER-FAIL --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/$$mode.iso" >/dev/null 2>&1; \
	  set +e; timeout 8s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/$$mode.iso" -m 256M -display none -serial "file:$$test_root/$$mode.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	  if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/$$mode.log"; echo "QEMU initial userspace $$mode test exited unexpectedly: $$qemu_status"; exit 1; fi; \
	  if [ "$$mode" = missing ]; then grep -q 'initial userspace: executable is missing from /sata' "$$test_root/$$mode.log"; \
	  else grep -q 'initial userspace: executable is not a valid supported ELF' "$$test_root/$$mode.log"; fi; \
	done; \
	echo 'Missing/invalid initial userspace QEMU tests: PASS'

qemu-test-userspace-default: $(ISO) build_userspace
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-user-default.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-USER-DEFAULT --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/default.iso" >/dev/null 2>&1; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	mcopy -i "$$test_root/disk.img" userspace/ssm.elf ::/ssm.elf; \
	mcopy -i "$$test_root/disk.img" userspace/bas.elf ::/bas.elf; \
	mcopy -i "$$test_root/disk.img" userspace/chi.elf ::/chi.elf; \
	mcopy -i "$$test_root/disk.img" userspace/ssm/services.cfg ::/ssm.cfg; \
	set +e; timeout 8s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/default.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU default userspace smoke exited unexpectedly: $$qemu_status"; exit 1; fi; \
	grep -q 'initial userspace: SSM process published' "$$test_root/serial.log"; \
	grep -q 'SSM_RING3_STARTED' "$$test_root/serial.log"; \
	grep -q 'SSM_RUNNING id=base status=0' "$$test_root/serial.log"; \
	grep -q 'SSM_RUNNING id=child status=0' "$$test_root/serial.log"; \
	grep -q 'DEPENDENT_SERVICE_EXECUTED' "$$test_root/serial.log"; \
	grep -E 'initial userspace: SSM process published|SSM_RING3_STARTED|SSM_CONFIG_VALID|SSM_RUNNING id=|DEPENDENT_SERVICE_EXECUTED' "$$test_root/serial.log"; \
	echo 'Default initial userspace services QEMU test: PASS'

qemu-test-ssm-required-failure: $(ISO) build_userspace
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-ssm-required.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-SSM-REQUIRED --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	mcopy -i "$$test_root/disk.img" userspace/ssm.elf ::/ssm.elf; \
	mcopy -i "$$test_root/disk.img" userspace/bas.elf ::/bas.elf; \
	mcopy -i "$$test_root/disk.img" userspace/chi.elf ::/chi.elf; \
	mcopy -i "$$test_root/disk.img" userspace/ssm/services-required-failure.cfg ::/ssm.cfg; \
	set +e; timeout 8s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU required-service failure test exited unexpectedly: $$qemu_status"; exit 1; fi; \
	grep -q 'SSM_EXECUTABLE_MISSING id=required status=-2' "$$test_root/serial.log"; \
	grep -q 'SSM_STOP id=child status=0' "$$test_root/serial.log"; \
	grep -q 'SSM_STOP id=base status=0' "$$test_root/serial.log"; \
	child_line=$$(grep -n 'SSM_STOP id=child ' "$$test_root/serial.log" | cut -d: -f1); \
	base_line=$$(grep -n 'SSM_STOP id=base ' "$$test_root/serial.log" | cut -d: -f1); \
	test "$$child_line" -lt "$$base_line"; \
	grep -q 'SSM_ALL_SERVICES_STOPPED' "$$test_root/serial.log"; \
	echo 'Required service failure and rollback QEMU test: PASS'

qemu-test-ipc: $(ISO)
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-ipc-test.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=ipc/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-IPC-TEST --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	set +e; timeout 12s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU IPC runtime exited unexpectedly: $$qemu_status"; exit 1; fi; \
	cat "$$test_root/serial.log"; \
	grep -q 'IPC basic queue and FIFO: PASS' "$$test_root/serial.log"; \
	grep -q 'IPC blocked receiver wakeup: PASS' "$$test_root/serial.log"; \
	grep -q 'IPC close wakeup and reference cleanup: PASS' "$$test_root/serial.log"; \
	grep -q 'IPC blocked-process termination cleanup: PASS' "$$test_root/serial.log"; \
	echo 'Four-CPU IPC runtime QEMU test: PASS'

qemu-test-ipc-userspace: $(ISO) build_userspace
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-ipc-user-test.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=ipc-userspace/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-IPC-USER-TEST --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	mcopy -i "$$test_root/disk.img" userspace/ipc_parent.elf ::/ipcpar.elf; \
	mcopy -i "$$test_root/disk.img" userspace/ipc_child.elf ::/ipcchd.elf; \
	set +e; timeout 12s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU IPC userspace test exited unexpectedly: $$qemu_status"; exit 1; fi; \
	cat "$$test_root/serial.log"; \
	grep -q 'IPC_USERSPACE_PASS' "$$test_root/serial.log"; \
	echo 'Four-CPU Ring 3 IPC communication QEMU test: PASS'

qemu-test-shared-memory: $(ISO) build_userspace
	@set -eu; test_root=$$(mktemp -d /tmp/drakos-shm-test.XXXXXX); \
	trap 'rm -rf "$$test_root"' EXIT; \
	cp -a iso_root "$$test_root/root"; \
	sed 's/cmdline: drakos.mode=normal/cmdline: drakos.mode=verbose drakos.test=shared-memory-userspace/' limine.conf > "$$test_root/root/limine.conf"; \
	xorriso -as mkisofs -R -r -J -V DRAKOS-SHM-TEST --efi-boot limine-uefi-cd.bin --efi-boot-part --efi-boot-image "$$test_root/root" -o "$$test_root/test.iso" >/dev/null 2>&1; \
	truncate -s 64M "$$test_root/disk.img"; mkfs.fat -F 32 "$$test_root/disk.img" >/dev/null; \
	mcopy -i "$$test_root/disk.img" userspace/shared_parent.elf ::/shmpr.elf; \
	mcopy -i "$$test_root/disk.img" userspace/shared_child.elf ::/shmchd.elf; \
	set +e; timeout 15s qemu-system-x86_64 -cpu max -smp 4 -bios /usr/share/ovmf/OVMF.fd -cdrom "$$test_root/test.iso" -m 256M -display none -serial "file:$$test_root/serial.log" -monitor none -no-reboot -device ahci,id=ahci -drive "file=$$test_root/disk.img,format=raw,if=none,id=disk" -device ide-hd,bus=ahci.0,drive=disk; qemu_status=$$?; set -e; \
	if [ "$$qemu_status" -ne 124 ]; then cat "$$test_root/serial.log"; echo "QEMU shared memory test exited unexpectedly: $$qemu_status"; exit 1; fi; \
	cat "$$test_root/serial.log"; \
	grep -q 'SHARED_MEMORY_USERSPACE_PASS' "$$test_root/serial.log"; \
	echo 'Four-CPU Ring 3 shared-memory communication QEMU test: PASS'

debug: $(ISO) images seed_disk
	qemu-system-x86_64 \
		-cpu max \
		-bios /usr/share/ovmf/OVMF.fd \
		-cdrom $(ISO) \
		-m 256M \
		-display sdl \
		-serial stdio \
		-device qemu-xhci,id=xhci \
		-device usb-host,bus=xhci.0,vendorid=0x054c,productid=0x0ce6 \
		-device usb-kbd,bus=xhci.0 \
		-drive id=disk,file=$(DISK_IMG),if=none,format=raw \
		-device ahci,id=ahci \
		-device ide-hd,drive=disk,bus=ahci.0 \
		-drive id=nvme0,file=$(NVME_IMG),if=none,format=raw \
		-device nvme,serial=NVME1234,drive=nvme0 \
		-s -S

HOST_CXX ?= g++
build/initcall_registry_tests: tests/initcall_registry_test.cpp src/kernel/initcall_registry.cpp include/kernel/initcall_registry.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iinclude $< src/kernel/initcall_registry.cpp -o $@

test-initcalls: build/initcall_registry_tests
	./build/initcall_registry_tests

build/font_unicode_tests: tests/font_unicode_test.cpp include/font.hpp src/fonts/Lat2-Terminus16.psf
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iinclude $< -o $@

test-font: build/font_unicode_tests
	./build/font_unicode_tests src/fonts/Lat2-Terminus16.psf

build/ssm_core_tests: tests/ssm_core_test.cpp userspace/ssm/service_manager.cpp userspace/ssm/service_manager.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iuserspace/ssm tests/ssm_core_test.cpp userspace/ssm/service_manager.cpp -o $@

test-ssm: build/ssm_core_tests
	./build/ssm_core_tests

build/ipc_tests: tests/ipc_test.cpp src/kernel/ipc.cpp src/kernel/handle.cpp include/kernel/ipc.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -pthread -DDRAKOS_HOST_TEST -Iinclude $^ -o $@

test-ipc: build/ipc_tests
	./build/ipc_tests

build/user_stack_tests: tests/user_stack_test.cpp include/kernel/user_stack.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -Iinclude $< -o $@

test-user-stack: build/user_stack_tests
	./build/user_stack_tests

build/pmm_tests: tests/pmm_test.cpp src/memory/pmm.cpp include/memory/pmm.hpp include/kernel/limine_requests.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -DDRAKOS_HOST_TEST -Iinclude -Iinclude/memory -Iinclude/kernel $< src/memory/pmm.cpp -o $@

test-pmm: build/pmm_tests
	./build/pmm_tests

build/vmm_tests: tests/vmm_test.cpp tests/vm_region_test.cpp tests/page_cache_test.cpp tests/process_lifecycle_test.cpp tests/elf_loader_test.cpp src/kernel/elf_loader.cpp src/kernel/process.cpp src/kernel/vm_region.cpp src/kernel/handle.cpp src/kernel/shared_memory.cpp src/fs/page_cache.cpp src/fs/vfs.cpp src/memory/pmm.cpp src/memory/vmm.cpp include/memory/pmm.hpp include/memory/vmm.hpp include/kernel/limine_requests.hpp include/kernel/vm_region.hpp include/kernel/shared_memory.hpp include/kernel/elf_loader.hpp include/kernel/elf.hpp include/fs/page_cache.hpp include/kernel/thread.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -pthread -DDRAKOS_HOST_TEST -Iinclude -Iinclude/memory -Iinclude/kernel -Iinclude/fs -Iinclude/drivers $< tests/vm_region_test.cpp tests/page_cache_test.cpp tests/process_lifecycle_test.cpp tests/elf_loader_test.cpp src/kernel/elf_loader.cpp src/kernel/process.cpp src/kernel/vm_region.cpp src/kernel/handle.cpp src/kernel/shared_memory.cpp src/fs/page_cache.cpp src/fs/vfs.cpp src/memory/pmm.cpp src/memory/vmm.cpp -o $@

test-vmm: build/vmm_tests
	./build/vmm_tests

build/heap_tests: tests/heap_test.cpp src/memory/heap.cpp include/memory/heap.hpp include/memory/pmm.hpp include/memory/vmm.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -DDRAKOS_HOST_TEST -Iinclude -Iinclude/memory $< src/memory/heap.cpp -o $@

test-heap: build/heap_tests
	./build/heap_tests

build/vfs_handle_tests: tests/vfs_handle_test.cpp src/kernel/handle.cpp src/fs/vfs.cpp include/kernel/handle.hpp include/fs/vfs.hpp
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++20 -Wall -Wextra -Werror -pthread -DDRAKOS_HOST_TEST -Iinclude -Iinclude/fs -Iinclude/kernel -Iinclude/drivers $< src/kernel/handle.cpp src/fs/vfs.cpp -o $@

test-handles: build/vfs_handle_tests
	./build/vfs_handle_tests

test-vm-regions: test-vmm
