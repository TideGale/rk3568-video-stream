// ============================================================
// ctrl.h  自写字符驱动 /dev/cam_ctrl 的用户态 epoll 控制模块
//
// 旁路设计：板子未加载 cam_ctrl.ko 时自动降级，不影响视频推流和语音。
// ============================================================

#ifndef CTRL_H
#define CTRL_H

#define CTRL_DEV_PATH "/dev/cam_ctrl"
#define CTRL_SHOT_DIR "/root"

// 打开设备节点并创建 epoll 实例，失败返回 -1（调用方可忽略继续运行）
int  ctrl_init(const char *dev_path);

// pthread 入口，arg 传 volatile int * 的停止标志
void *ctrl_thread(void *arg);

// 熄灭指示灯并释放 epoll 与设备句柄
void ctrl_deinit(void);

#endif
