# v3.0 驱动开发与实测证据图

| 编号 | 文件名 | 内容说明 |
| --- | --- | --- |
| 01 | `01_this_module_size_diff_3c0_vs_340.jpg` | `readelf -SW` 对比板子原装 `goodix.ko`（`0x3c0`）与主线 4.19.232 编译的 `hello.ko`（`0x340`），差 `0x80`（128 字节），定位 `trace_module_notify` Oops 根因 |
| 02 | `02_hello_ko_this_module_aligned_3c0.jpg` | 切换 Rockchip BSP `develop-4.19` 源码并套用板子 `board.config` 重编后，`vermagic` 一致且 `this_module` 精确对齐为 `0x3c0` |
| 03 | `03_hello_ko_insmod_rmmod_ok.jpg` | RK3568 实机 `insmod /tmp/hello.ko` 加载成功、`lsmod` 查看到模块、`rmmod hello` 干净卸载且 `dmesg` 正常打印 |
| 04 | `04_cam_ctrl_epoll_test.jpg` | RK3568 实机解绑 `gpio_keys_polled` 后加载 `cam_ctrl.ko` 并运行 `test_epoll`，实测 `S702`/`S703` 按键唤醒延迟 244~663 us，25ms 消抖过滤 3 次硬件抖动（`irq=8 valid=4 bounce=3 drop=0`），LED 与蜂鸣器反馈正常 |
| 05 | `05_capture_v3_ctrl_integration.jpg` | `capture` v3.0 主程序满载采集推流（15.1 fps、0 丢帧、RSS 7784 KB）下通过 `epoll` 接入 `/dev/cam_ctrl`：实测按键唤醒延迟 132~251 us，`S702` 触发拍照落盘 `/root/shot_key_*.jpg`（18 KB），`S703` 输出驱动统计（`irq=67 valid=13 bounce=12 drop=0`）与实时状态 JSON |
