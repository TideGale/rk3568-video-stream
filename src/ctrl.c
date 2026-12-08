// ============================================================
// ctrl.c  通过 epoll 监听 /dev/cam_ctrl 按键并联动拍照、状态与 LED/蜂鸣器
//
// 按键分工：
//   S702 (CAM_KEY_SHOT) -> 抓取最新一帧 MJPEG 落盘，闪 LED1，蜂鸣器短响
//   S703 (CAM_KEY_MODE) -> 翻转 LED2，读取驱动中断统计与系统推流状态快照
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include "ctrl.h"
#include "network.h"
#include "cam_ctrl_uapi.h"

static int      g_ctrl_fd  = -1;
static int      g_ep_fd    = -1;
static uint32_t g_mode_led = 0;

// 获取与内核 ktime_get_ns() 同源的单调时钟纳秒数，用来算 epoll 唤醒延迟
static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

// 通过 ioctl 控制单颗 LED 亮灭，驱动未就绪时直接跳过
static void ctrl_set_led(uint32_t id, uint32_t on)
{
	struct cam_ctrl_led led;

	if (g_ctrl_fd < 0)
		return;

	led.id = id;
	led.on = on;
	ioctl(g_ctrl_fd, CAM_CTRL_IOC_SET_LED, &led);
}

// 触发蜂鸣器短响 ms 毫秒，关闭动作由内核 delayed_work 定时完成
static void ctrl_beep(uint32_t ms)
{
	if (g_ctrl_fd < 0)
		return;

	ioctl(g_ctrl_fd, CAM_CTRL_IOC_BEEP_MS, &ms);
}

// 抓取推流模块缓存的最新一帧 MJPEG 落盘
static int ctrl_save_shot(void)
{
	unsigned char *buf = NULL;
	size_t len = 0;
	unsigned long seq = 0;
	char path[128];
	FILE *fp;

	if (net_get_frame(&buf, &len, &seq) < 0)
	{
		fprintf(stderr, "[CTRL] 还没采到帧，跳过按键拍照\n");
		return -1;
	}

	snprintf(path, sizeof(path), "%s/shot_key_%ld_%lu.jpg",
		 CTRL_SHOT_DIR, (long)time(NULL), seq);

	fp = fopen(path, "wb");
	if (fp == NULL)
	{
		perror("[CTRL] 打开拍照输出文件失败");
		free(buf);
		return -1;
	}

	if (fwrite(buf, 1, len, fp) != len)
	{
		perror("[CTRL] 写入拍照文件失败");
		fclose(fp);
		free(buf);
		return -1;
	}

	fclose(fp);
	free(buf);
	printf("[CTRL] 按键拍照已保存: %s (%zu 字节)\n", path, len);
	return 0;
}

// 打开 /dev/cam_ctrl 并挂进 epoll；没加载驱动时打印提示后返回 -1 走旁路降级
int ctrl_init(const char *dev_path)
{
	struct epoll_event ev;

	// 用 O_NONBLOCK 打开，配合 epoll 每次把内核环形队列里的事件全部读空
	g_ctrl_fd = open(dev_path, O_RDWR | O_NONBLOCK);
	if (g_ctrl_fd < 0)
	{
		fprintf(stderr, "[CTRL] 未检测到 %s (%s)，跳过硬件控制，主程序正常启动\n",
			dev_path, strerror(errno));
		return -1;
	}

	// 创建 epoll 实例，事件就绪时再唤醒线程，不占 CPU 轮询
	g_ep_fd = epoll_create1(0);
	if (g_ep_fd < 0)
	{
		perror("[CTRL] epoll_create1 失败");
		close(g_ctrl_fd);
		g_ctrl_fd = -1;
		return -1;
	}

	memset(&ev, 0, sizeof(ev));
	ev.events  = EPOLLIN;
	ev.data.fd = g_ctrl_fd;

	if (epoll_ctl(g_ep_fd, EPOLL_CTL_ADD, g_ctrl_fd, &ev) < 0)
	{
		perror("[CTRL] epoll_ctl 添加监听失败");
		close(g_ep_fd);
		close(g_ctrl_fd);
		g_ep_fd = -1;
		g_ctrl_fd = -1;
		return -1;
	}

	// 启动成功：点亮 LED0 表示主程序运行中，蜂鸣器短响提示
	ctrl_set_led(0, 1);
	ctrl_beep(60);
	printf("[CTRL] 已接入 %s (epoll 监听就绪)\n", dev_path);
	return 0;
}

// 硬件控制监听线程：等待内核按键事件，触发拍照落盘或驱动统计快照
void *ctrl_thread(void *arg)
{
	volatile int *stop = (volatile int *)arg;
	struct epoll_event events[4];

	while (!(*stop))
	{
		// 200ms 超时用来响应退出标志 g_stop，平时阻塞睡眠不占 CPU
		int n = epoll_wait(g_ep_fd, events, 4, 200);
		if (n < 0)
		{
			if (errno == EINTR)
				continue;
			perror("[CTRL] epoll_wait 出错");
			break;
		}
		if (n == 0)
			continue;

		struct cam_ctrl_event cev;
		// 循环读到内核返回 EAGAIN，避免一次唤醒漏掉队列里的后续事件
		while (read(g_ctrl_fd, &cev, sizeof(cev)) == (ssize_t)sizeof(cev))
		{
			uint64_t now = mono_ns();
			// 计算从内核消抖确认到用户态收到事件之间的唤醒延迟
			uint64_t lat_us = (now > cev.ktime_ns) ? (now - cev.ktime_ns) / 1000ULL : 0;

			printf("[CTRL] 按键 id=%u (%s) seq=%u epoll_lat=%llu us\n",
			       cev.key_id,
			       cev.key_id == CAM_KEY_SHOT ? "S702_SHOT" : "S703_MODE",
			       cev.seq,
			       (unsigned long long)lat_us);

			if (cev.key_id == CAM_KEY_SHOT)
			{
				// S702：亮 LED1 + 蜂鸣器提示 + 抓取最新一帧 MJPEG 存盘
				ctrl_set_led(1, 1);
				ctrl_beep(80);
				ctrl_save_shot();
				usleep(120000);
				ctrl_set_led(1, 0);
			}
			else
			{
				// S703：翻转 LED2，读取驱动中断统计与推流/预览系统状态
				struct cam_ctrl_stats st;
				char status_buf[512];

				g_mode_led = !g_mode_led;
				ctrl_set_led(2, g_mode_led);
				ctrl_beep(40);

				memset(&st, 0, sizeof(st));
				ioctl(g_ctrl_fd, CAM_CTRL_IOC_GET_STATS, &st);
				net_format_status(status_buf, sizeof(status_buf));

				printf("[CTRL] 驱动统计 irq=%u valid=%u bounce=%u drop=%u | 系统状态 %s\n",
				       st.irq_cnt, st.valid_cnt, st.bounce_cnt, st.drop_cnt, status_buf);
			}
		}
	}

	printf("[CTRL] 控制线程退出\n");
	return NULL;
}

// 退出收尾：熄灭全部 LED，关掉设备句柄和 epoll 实例
void ctrl_deinit(void)
{
	if (g_ctrl_fd >= 0)
	{
		for (uint32_t i = 0; i < 4; i++)
			ctrl_set_led(i, 0);
		close(g_ctrl_fd);
		g_ctrl_fd = -1;
	}

	if (g_ep_fd >= 0)
	{
		close(g_ep_fd);
		g_ep_fd = -1;
	}
}
