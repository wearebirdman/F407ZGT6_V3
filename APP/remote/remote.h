#ifndef __REMOTE_H
#define __REMOTE_H

#include <stdint.h>

/* 投屏服务 TCP 监听端口（PC 端 tools/screen_mirror.py 需保持一致） */
#define REMOTE_TCP_PORT 5001 /* 避开 APP/net 演示服务的 5000 端口 */

/* 图块尺寸：屏幕 240x320 按 32x32 分块（8 列 x 10 行，最右列宽 16） */
#define REMOTE_TILE_SIZE 32
#define REMOTE_TILE_MAX_PIXELS (REMOTE_TILE_SIZE * REMOTE_TILE_SIZE)

/* 包头类型 */
#define REMOTE_PKT_TILE  1 /* PC -> MCU：一个图像块 */
#define REMOTE_PKT_TOUCH 2 /* MCU -> PC：一个触摸事件 */

/* 图块标志位 */
#define REMOTE_TILE_FLAG_RLE 0x01 /* payload 为 RLE，否则为原始 RGB565 */

/* 触摸事件编码（存放于包头 flags 字段） */
#define REMOTE_TOUCH_DOWN 0
#define REMOTE_TOUCH_MOVE 1
#define REMOTE_TOUCH_UP   2

/* 协议头：type(1) flags(1) x(2) y(2) w(2) h(2) len(4)，小端，共 14 字节 */
#define REMOTE_HDR_SIZE 14

/* 投屏服务入口：在 LCD 初始化与触摸校准完成后调用，永不返回 */
void Remote_ServeForever(void);

#endif /* __REMOTE_H */
