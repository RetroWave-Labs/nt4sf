# SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
# SPDX-License-Identifier: MIT

# Linux to NT 4 x86. The vendored sources can be overridden with a VirtualBox checkout.
VBOX_SRC ?= $(abspath vendor/virtualbox)
CROSS_COMPILE ?= i686-w64-mingw32-
CC := $(CROSS_COMPILE)gcc
CXX := $(CROSS_COMPILE)g++
WINDRES := $(CROSS_COMPILE)windres
OBJDUMP := $(CROSS_COMPILE)objdump
BUILD := build
UPSTREAM := $(VBOX_SRC)/src/VBox/Additions/common/VBoxGuest/lib/VBoxGuestR0LibSharedFolders.c

COMMON := -Os -march=i486 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -fno-strict-aliasing -MMD -MP
VBOX_FLAGS := -DIN_RING0 -DIN_GUEST -DIN_GUEST_R0 -DVBOX_WITH_HGCM -DIPRT_NO_CRT \
              -I$(VBOX_SRC)/include -I$(VBOX_SRC)/include/iprt/nocrt -include devioctl.h
# MinGW's DDK headers expose their earliest complete declarations at NT 5.0.
# Use only the NT 4 ABI subset in driver.c and validate the resulting PE imports.
DDK_DIR ?= $(dir $(shell $(CC) -print-file-name=libntoskrnl.a))../include/ddk
NT_LINK := -nostdlib -Wl,--major-os-version,4,--minor-os-version,0,--disable-dynamicbase,--disable-nxcompat
COMMON_OBJECTS := $(BUILD)/device.o $(BUILD)/hgcm.o $(BUILD)/vboxsf.o
OBJECTS := $(BUILD)/driver.o $(BUILD)/shared.o $(COMMON_OBJECTS)
DRIVE_OBJECTS := $(BUILD)/filesystem.o $(BUILD)/sfdrive.o $(COMMON_OBJECTS)

.PHONY: all check iso
all: check

$(BUILD):
	mkdir -p $@

.PHONY: check-version
$(BUILD)/version.h: version.py VERSION check-version | $(BUILD)
	./version.py $@

$(BUILD)/%.res.o: version.rc $(BUILD)/version.h
	$(WINDRES) -I$(BUILD) -DRES_$(basename $*) -DIMAGE_NAME=$* -O coff $< $@

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(COMMON) -std=gnu11 -I$(DDK_DIR) -D_WIN32_WINNT=0x0500 -DNTDDI_VERSION=0x05000000 -DNTDDI_WINVISTA=NTDDI_VISTA -c $< -o $@

$(BUILD)/%.o: %.cpp | $(BUILD)
	$(CXX) $(COMMON) $(VBOX_FLAGS) -D_WIN32_WINNT=0x0400 -std=gnu++11 -fno-exceptions -fno-rtti -fno-threadsafe-statics -c $< -o $@

$(BUILD)/vboxsf.o: $(UPSTREAM) | $(BUILD)
	$(CC) $(COMMON) $(VBOX_FLAGS) -D_WIN32_WINNT=0x0400 -std=gnu11 -c $< -o $@

$(BUILD)/nt4sf.sys: $(OBJECTS) $(BUILD)/nt4sf.sys.res.o
	$(CC) $(NT_LINK) -shared -Wl,--entry,_DriverEntry@8,--subsystem,native:4.0,--exclude-all-symbols -o $@ $^ -lntoskrnl

$(BUILD)/runner.o: runner.c | $(BUILD)
	$(CC) $(COMMON) -std=gnu11 -D_WIN32_WINNT=0x0400 -c $< -o $@

$(BUILD)/nt4test.exe: $(BUILD)/runner.o $(BUILD)/nt4test.exe.res.o
	$(CC) $(NT_LINK) -Wl,--entry,_entry@0,--subsystem,console:4.0 -o $@ $^ -ladvapi32 -luser32 -lkernel32

$(BUILD)/nt4drive.sys: $(DRIVE_OBJECTS) $(BUILD)/nt4drive.sys.res.o
	$(CC) $(NT_LINK) -shared -Wl,--entry,_DriverEntry@8,--subsystem,native:4.0,--exclude-all-symbols -o $@ $^ -lntoskrnl -lhal -lgcc

$(BUILD)/mount.o: runner.c | $(BUILD)
	$(CC) $(COMMON) -std=gnu11 -D_WIN32_WINNT=0x0400 -DNT4SF_MOUNT -c $< -o $@

$(BUILD)/nt4mount.exe: $(BUILD)/mount.o $(BUILD)/nt4mount.exe.res.o
	$(CC) $(NT_LINK) -Wl,--entry,_entry@0,--subsystem,console:4.0 -o $@ $^ -ladvapi32 -luser32 -lkernel32

$(BUILD)/boot.o: runner.c | $(BUILD)
	$(CC) $(COMMON) -std=gnu11 -D_WIN32_WINNT=0x0400 -DNT4SF_MOUNT -DNT4SF_BOOT -c $< -o $@

$(BUILD)/nt4boot.exe: $(BUILD)/boot.o $(BUILD)/nt4boot.exe.res.o
	$(CC) $(NT_LINK) -Wl,--entry,_entry@0,--subsystem,console:4.0 -o $@ $^ -ladvapi32 -luser32 -lkernel32

$(BUILD)/rwcheck.o: rwcheck.c | $(BUILD)
	$(CC) $(COMMON) -std=gnu11 -D_WIN32_WINNT=0x0400 -c $< -o $@

$(BUILD)/nt4check.exe: $(BUILD)/rwcheck.o $(BUILD)/nt4check.exe.res.o
	$(CC) $(NT_LINK) -Wl,--entry,_entry@0,--subsystem,console:4.0 -o $@ $^ -luser32 -lkernel32

BINARIES := $(BUILD)/nt4sf.sys $(BUILD)/nt4test.exe $(BUILD)/nt4drive.sys $(BUILD)/nt4mount.exe $(BUILD)/nt4check.exe
check: $(BINARIES) $(BUILD)/nt4boot.exe
	./check-pe.py --check-version "$(VBOX_SRC)/tools/win.x86/exports/nt4" $^

VBOX_SOURCE_OBJECTS := $(BUILD)/hgcm.o $(BUILD)/shared.o $(BUILD)/sfdrive.o $(BUILD)/vboxsf.o
VBOX_ROOT_FILE := $(BUILD)/vbox-root

# GCC records the selected tree in its dependency files. Ignore stale paths
# when migrating an existing build or switching VBOX_SRC.
ifeq ($(file <$(VBOX_ROOT_FILE)),$(abspath $(VBOX_SRC)))
-include $(VBOX_SOURCE_OBJECTS:.o=.d)
else
.PHONY: vbox-root-changed
$(VBOX_ROOT_FILE): vbox-root-changed
endif
$(VBOX_ROOT_FILE): | $(BUILD)
	$(RM) $(VBOX_SOURCE_OBJECTS:.o=.d)
	@printf '%s\n' "$(abspath $(VBOX_SRC))" > $@

$(VBOX_SOURCE_OBJECTS): $(VBOX_ROOT_FILE)
-include $(addprefix $(BUILD)/,device.d driver.d filesystem.d runner.d mount.d boot.d rwcheck.d)

MAKENSIS ?= makensis
.PHONY: installer
installer: $(BUILD)/nt4sf.exe
	./check-pe.py --check-version --gui "$(VBOX_SRC)/tools/win.x86/exports/nt4" $<

$(BUILD)/vboxsrc.zip: $(VBOX_SOURCE_OBJECTS) pack-vbox.py LICENSE NOTICE.txt $(VBOX_SRC)/COPYING $(VBOX_SRC)/COPYING.CDDL
	./pack-vbox.py "$(VBOX_SRC)" $@ $(VBOX_SOURCE_OBJECTS:.o=.d)

$(BUILD)/nt4sf.exe: setup.nsi $(BUILD)/version.h $(BUILD)/vboxsrc.zip $(BUILD)/nt4boot.exe $(BUILD)/nt4drive.sys $(BUILD)/nt4check.exe
	$(MAKENSIS) -V2 -WX $<

iso: check installer $(BUILD)/nt4sf-install.iso
$(BUILD)/nt4sf-install.iso: $(BUILD)/nt4sf.exe $(BUILD)/nt4check.exe $(BUILD)/vboxsrc.zip LICENSE NOTICE.txt
	genisoimage -quiet -V NT4SF_SETUP -o $@ $^

.PHONY: manual-iso
manual-iso: check $(BUILD)/nt4sf-manual.iso
$(BUILD)/nt4sf-manual.iso: $(BINARIES) $(BUILD)/nt4boot.exe $(BUILD)/vboxsrc.zip LICENSE NOTICE.txt
	genisoimage -quiet -V NT4SF_MANUAL -o $@ $^
