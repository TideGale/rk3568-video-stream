// ============================================================
// test_epoll.c  独立用户态 epoll 驱动验证程序
// ============================================================

#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include "cam_ctrl_uapi.h"

// 获取单调时钟纳秒数，和内核 ktime_get_ns() 同源，用来计算唤醒延迟
static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

// 独立验证 /dev/cam_ctrl 的按键中断、epoll 唤醒延迟与 LED/蜂鸣器 ioctl
int main(void)
{
	// 非阻塞打开设备，配合 epoll 一次把队列里积压的事件全部读空
	int fd = open("/dev/cam_ctrl", O_RDWR | O_NONBLOCK);
	if (fd < 0)
	{
		perror("open /dev/cam_ctrl");
		return 1;
	}

	// 启动自检：点亮 LED0 并让蜂鸣器短响 60ms
	struct cam_ctrl_led led = { .id = 0, .on = 1 };
	ioctl(fd, CAM_CTRL_IOC_SET_LED, &led);
	uint32_t beep = 60;
	ioctl(fd, CAM_CTRL_IOC_BEEP_MS, &beep);

	// 创建 epoll 实例并监听 /dev/cam_ctrl 可读事件
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
	epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);

	printf("epoll listening /dev/cam_ctrl... Press S702 or S703 (Ctrl+C to exit)\n");
	uint32_t led0_state = 1;

	while (1)
	{
		struct epoll_event out[4];
		// 无限阻塞等待按键事件，不空转占 CPU
		int n = epoll_wait(ep, out, 4, -1);
		if (n < 0)
		{
			if (errno == EINTR)
				continue;
			perror("epoll_wait");
			break;
		}

		struct cam_ctrl_event cev;
		// 一直读到返回 EAGAIN，防止一次唤醒漏掉队列里的后续事件
		while (read(fd, &cev, sizeof(cev)) == (ssize_t)sizeof(cev))
		{
			uint64_t now = mono_ns();
			uint64_t lat_us = (now > cev.ktime_ns) ? (now - cev.ktime_ns) / 1000 : 0;

			printf("[KEY] id=%u (%s) seq=%u epoll_wakeup_latency=%llu us\n",
			       cev.key_id,
			       cev.key_id == CAM_KEY_SHOT ? "S702_SHOT" : "S703_MODE",
			       cev.seq,
			       (unsigned long long)lat_us);

			if (cev.key_id == CAM_KEY_SHOT)
			{
				// S702：闪一下 LED1 并短响蜂鸣器，模拟拍照提示
				led.id = 1;
				led.on = 1;
				ioctl(fd, CAM_CTRL_IOC_SET_LED, &led);
				beep = 60;
				ioctl(fd, CAM_CTRL_IOC_BEEP_MS, &beep);
				usleep(120000);
				led.on = 0;
				ioctl(fd, CAM_CTRL_IOC_SET_LED, &led);
			}
			else
			{
				// S703：翻转 LED0 并读取内核中断/消抖/丢包统计
				led0_state = !led0_state;
				led.id = 0;
				led.on = led0_state;
				ioctl(fd, CAM_CTRL_IOC_SET_LED, &led);

				struct cam_ctrl_stats st;
				if (ioctl(fd, CAM_CTRL_IOC_GET_STATS, &st) == 0)
				{
					printf("[STATS] irq=%u valid=%u bounce=%u drop=%u\n",
					       st.irq_cnt, st.valid_cnt, st.bounce_cnt, st.drop_cnt);
				}
			}
		}
	}

	close(ep);
	close(fd);
	return 0;
}
