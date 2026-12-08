// ============================================================
// cam_ctrl.c  RK3568 板载按键/LED/蜂鸣器 platform_driver 字符驱动
//
// 核心机制：下降沿中断 + 25ms delayed_work 消抖 + 16 槽自旋锁环形事件队列
//           + 等待队列 + .poll 支持 epoll + .unlocked_ioctl 控制外设与查统计
// ============================================================

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include "cam_ctrl_uapi.h"

#define DRV_NAME	"cam_ctrl"
#define EV_RING_CAP	16
#define DEBOUNCE_MS	25
#define NUM_LEDS	4
#define NUM_KEYS	2

#define GPIO_KEY_S702	40	// GPIO1_B0
#define GPIO_KEY_S703	42	// GPIO1_B2
#define GPIO_BUZZER	111	// GPIO3_B7

static const int led_gpios[NUM_LEDS] = { 120, 121, 123, 124 };	// GPIO3_D0/D1/D3/D4
static const char *led_names[NUM_LEDS] = { "cam_led0", "cam_led1", "cam_led2", "cam_led3" };

// 单个按键的上下文，irq 里调度 dwork，避免把阻塞或队列操作放进硬中断
struct cam_key_ctx
{
	int gpio;
	int irq;
	u32 key_id;
	const char *name;
	struct delayed_work dwork;		// 25ms 消抖延迟工作
	struct cam_ctrl_dev *parent;		// 回指设备结构体，方便回调拿到环形队列
};

// 驱动全局设备对象，集中管事件环形缓冲、等待队列、外设统计与 misc 设备
struct cam_ctrl_dev
{
	struct cam_key_ctx keys[NUM_KEYS];
	struct delayed_work beep_off_work;	// 蜂鸣器定时关闭工作，不在 ioctl 里 msleep 阻塞

	struct cam_ctrl_event ring[EV_RING_CAP];
	int head;				// 写入下标（队头）
	int tail;				// 读取下标（队尾）
	int count;				// 队列当前积压事件数，用来区分满与空

	spinlock_t lock;			// 保护环形缓冲与 stats，中断/工作队列/用户读取共用
	wait_queue_head_t wq;			// 没有事件时让 read/poll 阻塞在这里
	struct cam_ctrl_stats stats;
	struct miscdevice miscdev;
};

static struct cam_ctrl_dev *g_cam_dev;

// 按键底半部（25ms 消抖到期后执行）：复查低电平确认有效按下，再入队唤醒用户态
static void cam_key_work_fn(struct work_struct *work)
{
	struct cam_key_ctx *k = container_of(to_delayed_work(work), struct cam_key_ctx, dwork);
	struct cam_ctrl_dev *dev = k->parent;
	unsigned long flags;
	struct cam_ctrl_event ev;

	// 25ms 后复查电平，若已回高则判定为机械抖动
	if (gpio_get_value(k->gpio) != 0)
	{
		spin_lock_irqsave(&dev->lock, flags);
		dev->stats.bounce_cnt++;
		spin_unlock_irqrestore(&dev->lock, flags);
		return;
	}

	ev.key_id = k->key_id;
	// 在确定有效按下时打单调时钟戳，用户态 epoll 醒来就能算真实唤醒延迟
	ev.ktime_ns = ktime_get_ns();

	spin_lock_irqsave(&dev->lock, flags);
	dev->stats.valid_cnt++;
	ev.seq = dev->stats.valid_cnt;

	if (dev->count == EV_RING_CAP)
	{
		// 队列满时覆盖最旧事件，保住最新按键不卡死
		dev->tail = (dev->tail + 1) % EV_RING_CAP;
		dev->count--;
		dev->stats.drop_cnt++;
	}
	dev->ring[dev->head] = ev;
	dev->head = (dev->head + 1) % EV_RING_CAP;
	dev->count++;
	spin_unlock_irqrestore(&dev->lock, flags);

	// 唤醒等待队列上阻塞的 read 或 epoll_wait
	wake_up_interruptible(&dev->wq);
}

// 按键顶半部硬中断：只做计数和重置 25ms 消抖定时器，不能睡眠
static irqreturn_t cam_key_isr(int irq, void *data)
{
	struct cam_key_ctx *k = data;
	struct cam_ctrl_dev *dev = k->parent;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->stats.irq_cnt++;
	spin_unlock_irqrestore(&dev->lock, flags);

	// 25ms 内再有抖动会用 mod_delayed_work 往后顺延定时器
	mod_delayed_work(system_wq, &k->dwork, msecs_to_jiffies(DEBOUNCE_MS));
	return IRQ_HANDLED;
}

// 蜂鸣器延时结束回调，拉低 GPIO 关闭鸣叫
static void cam_beep_off_fn(struct work_struct *work)
{
	gpio_set_value(GPIO_BUZZER, 0);
}

// 读取一条按键事件，非阻塞且无事件时回 -EAGAIN，阻塞时在等待队列休眠
static ssize_t cam_ctrl_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{
	struct cam_ctrl_dev *dev = g_cam_dev;
	struct cam_ctrl_event ev;
	unsigned long flags;
	int ret;

	if (len < sizeof(ev))
		return -EINVAL;

	for (;;)
	{
		spin_lock_irqsave(&dev->lock, flags);
		if (dev->count > 0)
		{
			ev = dev->ring[dev->tail];
			dev->tail = (dev->tail + 1) % EV_RING_CAP;
			dev->count--;
			spin_unlock_irqrestore(&dev->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&dev->lock, flags);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		// 用 READ_ONCE 防止编译器把 dev->count 缓存到寄存器里导致死等
		ret = wait_event_interruptible(dev->wq, READ_ONCE(dev->count) > 0);
		if (ret)
			return ret;
	}

	// copy_to_user 可能触发缺页睡眠，必须在释放自旋锁之后再拷贝给用户态
	if (copy_to_user(buf, &ev, sizeof(ev)))
		return -EFAULT;

	return sizeof(ev);
}

// 供 select/poll/epoll 查询可读状态，把进程挂到 dev->wq 等待队列上
static __poll_t cam_ctrl_poll(struct file *filp, poll_table *wait)
{
	struct cam_ctrl_dev *dev = g_cam_dev;
	unsigned long flags;
	__poll_t mask = 0;

	poll_wait(filp, &dev->wq, wait);

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&dev->lock, flags);

	return mask;
}

// 处理用户态控制命令：点亮/熄灭 LED、蜂鸣器定时鸣叫、读取中断统计
static long cam_ctrl_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct cam_ctrl_dev *dev = g_cam_dev;
	struct cam_ctrl_led led;
	struct cam_ctrl_stats st;
	unsigned long flags;
	u32 ms;

	switch (cmd)
	{
	case CAM_CTRL_IOC_SET_LED:
		if (copy_from_user(&led, (void __user *)arg, sizeof(led)))
			return -EFAULT;
		if (led.id >= NUM_LEDS)
			return -EINVAL;
		gpio_set_value(led_gpios[led.id], led.on ? 1 : 0);
		return 0;

	case CAM_CTRL_IOC_BEEP_MS:
		if (copy_from_user(&ms, (void __user *)arg, sizeof(ms)))
			return -EFAULT;
		// 限幅 10ms 到 2000ms，防止非法大参数让蜂鸣器长时间长鸣
		if (ms < 10)
			ms = 10;
		if (ms > 2000)
			ms = 2000;
		gpio_set_value(GPIO_BUZZER, 1);
		mod_delayed_work(system_wq, &dev->beep_off_work, msecs_to_jiffies(ms));
		return 0;

	case CAM_CTRL_IOC_GET_STATS:
		// 先在自旋锁里快照 stats，出锁后再拷贝到用户态
		spin_lock_irqsave(&dev->lock, flags);
		st = dev->stats;
		spin_unlock_irqrestore(&dev->lock, flags);
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations cam_ctrl_fops =
{
	.owner          = THIS_MODULE,
	.read           = cam_ctrl_read,
	.poll           = cam_ctrl_poll,
	.unlocked_ioctl = cam_ctrl_ioctl,
};

// 设备匹配成功时初始化资源：申请 LED/蜂鸣器/按键 GPIO、挂下降沿中断、注册 /dev/cam_ctrl
static int cam_ctrl_probe(struct platform_device *pdev)
{
	struct cam_ctrl_dev *dev;
	int i, j, ret;

	// 使用 devm_kzalloc 随设备生命周期自动释放设备结构体
	dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	spin_lock_init(&dev->lock);
	init_waitqueue_head(&dev->wq);
	INIT_DELAYED_WORK(&dev->beep_off_work, cam_beep_off_fn);
	g_cam_dev = dev;
	platform_set_drvdata(pdev, dev);

	// 申请 4 路 LED，初始全灭
	for (i = 0; i < NUM_LEDS; i++)
	{
		ret = gpio_request_one(led_gpios[i], GPIOF_OUT_INIT_LOW, led_names[i]);
		if (ret)
		{
			dev_err(&pdev->dev, "request led gpio %d failed: %d\n", led_gpios[i], ret);
			goto err_leds;
		}
	}

	// 申请蜂鸣器 GPIO，初始静音
	ret = gpio_request_one(GPIO_BUZZER, GPIOF_OUT_INIT_LOW, "cam_buzzer");
	if (ret)
	{
		dev_err(&pdev->dev, "request buzzer gpio %d failed: %d\n", GPIO_BUZZER, ret);
		goto err_leds;
	}

	dev->keys[0].gpio = GPIO_KEY_S702;
	dev->keys[0].key_id = CAM_KEY_SHOT;
	dev->keys[0].name = "cam_key_s702";
	dev->keys[1].gpio = GPIO_KEY_S703;
	dev->keys[1].key_id = CAM_KEY_MODE;
	dev->keys[1].name = "cam_key_s703";

	// 逐路申请按键 GPIO 并绑定下降沿中断
	for (j = 0; j < NUM_KEYS; j++)
	{
		dev->keys[j].parent = dev;
		INIT_DELAYED_WORK(&dev->keys[j].dwork, cam_key_work_fn);

		ret = gpio_request_one(dev->keys[j].gpio, GPIOF_IN, dev->keys[j].name);
		if (ret)
		{
			dev_err(&pdev->dev, "request key gpio %d failed: %d\n", dev->keys[j].gpio, ret);
			goto err_keys;
		}

		dev->keys[j].irq = gpio_to_irq(dev->keys[j].gpio);
		if (dev->keys[j].irq < 0)
		{
			ret = dev->keys[j].irq;
			gpio_free(dev->keys[j].gpio);
			goto err_keys;
		}

		ret = request_irq(dev->keys[j].irq, cam_key_isr,
				  IRQF_TRIGGER_FALLING, dev->keys[j].name, &dev->keys[j]);
		if (ret)
		{
			dev_err(&pdev->dev, "request_irq %d failed: %d\n", dev->keys[j].irq, ret);
			gpio_free(dev->keys[j].gpio);
			goto err_keys;
		}
	}

	// 动态次设备号注册 misc 设备，自动生成 /dev/cam_ctrl
	dev->miscdev.minor = MISC_DYNAMIC_MINOR;
	dev->miscdev.name = DRV_NAME;
	dev->miscdev.fops = &cam_ctrl_fops;
	ret = misc_register(&dev->miscdev);
	if (ret)
	{
		dev_err(&pdev->dev, "misc_register failed: %d\n", ret);
		goto err_keys_all;
	}

	dev_info(&pdev->dev, "cam_ctrl probed: /dev/%s ready (S702=%d, S703=%d)\n",
		 DRV_NAME, GPIO_KEY_S702, GPIO_KEY_S703);
	return 0;

// 申请失败时按注册逆序回收中断、工作队列和 GPIO，防止泄漏
err_keys_all:
	j = NUM_KEYS;
err_keys:
	while (--j >= 0)
	{
		free_irq(dev->keys[j].irq, &dev->keys[j]);
		cancel_delayed_work_sync(&dev->keys[j].dwork);
		gpio_free(dev->keys[j].gpio);
	}
	cancel_delayed_work_sync(&dev->beep_off_work);
	gpio_free(GPIO_BUZZER);
err_leds:
	while (--i >= 0)
		gpio_free(led_gpios[i]);
	return ret;
}

// 驱动卸载清理：先摘除设备节点，再注销中断与同步取消延迟工作，最后灭灯停蜂鸣并还 GPIO
static int cam_ctrl_remove(struct platform_device *pdev)
{
	struct cam_ctrl_dev *dev = platform_get_drvdata(pdev);
	int i;

	misc_deregister(&dev->miscdev);

	for (i = 0; i < NUM_KEYS; i++)
	{
		// 先 free_irq 再 cancel_delayed_work_sync，保证不会有新中断重新调度工作队列
		free_irq(dev->keys[i].irq, &dev->keys[i]);
		cancel_delayed_work_sync(&dev->keys[i].dwork);
		gpio_free(dev->keys[i].gpio);
	}

	cancel_delayed_work_sync(&dev->beep_off_work);
	gpio_set_value(GPIO_BUZZER, 0);
	gpio_free(GPIO_BUZZER);

	for (i = 0; i < NUM_LEDS; i++)
	{
		gpio_set_value(led_gpios[i], 0);
		gpio_free(led_gpios[i]);
	}

	dev_info(&pdev->dev, "cam_ctrl removed cleanly\n");
	return 0;
}

static const struct of_device_id cam_ctrl_of_match[] =
{
	{ .compatible = "rk3568,cam-ctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, cam_ctrl_of_match);

static struct platform_driver cam_ctrl_driver =
{
	.probe  = cam_ctrl_probe,
	.remove = cam_ctrl_remove,
	.driver =
	{
		.name           = DRV_NAME,
		.of_match_table = cam_ctrl_of_match,
	},
};

static void cam_ctrl_pdev_release(struct device *dev)
{
}

static struct platform_device cam_ctrl_pdev =
{
	.name = DRV_NAME,
	.id   = -1,
	.dev  =
	{
		.release = cam_ctrl_pdev_release,
	},
};

// 模块加载：先注册板内 platform_device 再注册 platform_driver，免改设备树也能触发 probe
static int __init cam_ctrl_init(void)
{
	int ret = platform_device_register(&cam_ctrl_pdev);
	if (ret)
		return ret;

	ret = platform_driver_register(&cam_ctrl_driver);
	if (ret)
	{
		platform_device_unregister(&cam_ctrl_pdev);
		return ret;
	}
	return 0;
}

// 模块卸载：按注册逆序注销驱动和设备，自动触发 cam_ctrl_remove
static void __exit cam_ctrl_exit(void)
{
	platform_driver_unregister(&cam_ctrl_driver);
	platform_device_unregister(&cam_ctrl_pdev);
}

module_init(cam_ctrl_init);
module_exit(cam_ctrl_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tan Guoqiang");
MODULE_DESCRIPTION("RK3568 cam_ctrl platform driver with IRQ workqueue and poll");
