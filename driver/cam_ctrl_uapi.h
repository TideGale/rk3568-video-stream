// ============================================================
// cam_ctrl_uapi.h  cam_ctrl 驱动内核态与用户态共用接口定义
// ============================================================

#ifndef CAM_CTRL_UAPI_H
#define CAM_CTRL_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define CAM_KEY_SHOT	1	// S702: GPIO1_B0 (gpio 40)
#define CAM_KEY_MODE	2	// S703: GPIO1_B2 (gpio 42)

struct cam_ctrl_event
{
	uint32_t key_id;
	uint32_t seq;
	uint64_t ktime_ns;	// CLOCK_MONOTONIC 时间戳
};

struct cam_ctrl_led
{
	uint32_t id;		// 0..3 对应 D810..D813
	uint32_t on;		// 0=灭, 1=亮
};

struct cam_ctrl_stats
{
	uint32_t irq_cnt;
	uint32_t valid_cnt;
	uint32_t bounce_cnt;
	uint32_t drop_cnt;
};

#define CAM_CTRL_IOC_MAGIC	'C'
#define CAM_CTRL_IOC_SET_LED	_IOW(CAM_CTRL_IOC_MAGIC, 1, struct cam_ctrl_led)
#define CAM_CTRL_IOC_BEEP_MS	_IOW(CAM_CTRL_IOC_MAGIC, 2, uint32_t)
#define CAM_CTRL_IOC_GET_STATS	_IOR(CAM_CTRL_IOC_MAGIC, 3, struct cam_ctrl_stats)

#endif
