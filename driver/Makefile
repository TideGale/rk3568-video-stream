obj-m += cam_ctrl.o
KDIR  := $(HOME)/rk3568_drv/rk-kernel-4.19
PWD   := $(shell pwd)
CC    := aarch64-linux-gnu-gcc

all:
	make -C $(KDIR) M=$(PWD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules
	$(CC) -O2 -Wall -Wextra -o test_epoll test_epoll.c

clean:
	make -C $(KDIR) M=$(PWD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- clean
	rm -f test_epoll
