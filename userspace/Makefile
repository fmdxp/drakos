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


CROSS_COMPILE ?= x86_64-elf-
CXX = $(CROSS_COMPILE)g++
CC = $(CROSS_COMPILE)gcc
AS = $(CROSS_COMPILE)as
LD = $(CROSS_COMPILE)ld
PACKAGER = ../tools/drk-packager/drk-packager

CFLAGS = -O2 -fno-pie -fno-pic -fno-stack-protector -mno-red-zone -nostdlib -ffreestanding -I./libc/include
CXXFLAGS = -std=c++20 $(CFLAGS)

TARGET_ELF = hello.elf
TARGET_DRK = hello.drk
ARGS_ENV_TEST_ELF = args_env_test.elf
SSM_ELF = ssm.elf
SERVICE_ELFS = dia.elf chi.elf ret.elf bas.elf
IPC_TEST_ELFS = ipc_parent.elf ipc_child.elf
SHARED_MEMORY_TEST_ELFS = shared_parent.elf shared_child.elf
LIBC_OBJS = $(SRCS_C:.c=.o) $(SRCS_S:.S=.o)

SRCS_C = $(wildcard libc/*.c)
SRCS_CXX = hello.cpp
SRCS_S = $(wildcard libc/*.S)

OBJS = $(SRCS_C:.c=.o) $(SRCS_CXX:.cpp=.o) $(SRCS_S:.S=.o)

all: $(TARGET_DRK) $(ARGS_ENV_TEST_ELF) $(SSM_ELF) $(SERVICE_ELFS) $(IPC_TEST_ELFS) $(SHARED_MEMORY_TEST_ELFS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET_ELF): $(OBJS)
	$(LD) -T user.ld -o $(TARGET_ELF) $(OBJS)

$(TARGET_DRK): $(TARGET_ELF)
	$(PACKAGER) $(TARGET_ELF) $(TARGET_DRK)

$(ARGS_ENV_TEST_ELF): ../src/kernel/user_args_test_blob.S args_env_test.ld
	$(CC) $(CFLAGS) -c $< -o args_env_test.o
	$(LD) -T args_env_test.ld -o $@ args_env_test.o

$(SSM_ELF): $(LIBC_OBJS) ssm/main.o ssm/service_manager.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) ssm/main.o ssm/service_manager.o

dia.elf: $(LIBC_OBJS) services/diag.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) services/diag.o

chi.elf: $(LIBC_OBJS) services/child.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) services/child.o

ret.elf: $(LIBC_OBJS) services/retry.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) services/retry.o

bas.elf: $(LIBC_OBJS) services/base.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) services/base.o

ipc_parent.elf: $(LIBC_OBJS) ipc_parent.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) ipc_parent.o

ipc_child.elf: $(LIBC_OBJS) ipc_child.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) ipc_child.o

shared_parent.elf: $(LIBC_OBJS) shared_parent.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) shared_parent.o

shared_child.elf: $(LIBC_OBJS) shared_child.o user.ld
	$(LD) -T user.ld -o $@ $(LIBC_OBJS) shared_child.o

clean:
	rm -f *.o libc/*.o ssm/*.o services/*.o $(TARGET_ELF) $(TARGET_DRK) \
		$(ARGS_ENV_TEST_ELF) $(SSM_ELF) $(SERVICE_ELFS) $(IPC_TEST_ELFS) $(SHARED_MEMORY_TEST_ELFS)
