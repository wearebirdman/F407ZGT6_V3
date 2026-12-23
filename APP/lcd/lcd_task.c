#include "lcd_task.h"
#include "lcd.h"
#include "remote.h"
#include "touch_task.h"

/* 诊断心跳：LVGL 渲染循环计数（net diag 命令读取）；投屏模式下 LVGL 不运行，保持 0 */
volatile uint32_t g_LvglBeat = 0;

/* LCD 初始化完成标志（见 lcd_task.h） */
volatile uint8_t g_LcdReady = 0;

/* LCD 显示任务入口：LCD 初始化 → 等触摸校准完成 → 运行 PC 投屏服务 */
void Lcd_Disp(void *argument)
{
    (void)argument;

    Lcd_Init();     /* LCD 硬件初始化 */
    g_LcdReady = 1; /* 通知触摸任务：屏幕可用，可做首次触摸校准 */

    /* 等触摸任务完成校准（必要时），避免校准画面与投屏画面互相踩屏幕 */
    while (!g_TouchReady)
        osDelay(10);

    /* 屏幕交给投屏服务：原 LVGL 演示不再启动（RAM 释放），net diag 仍可读 g_LvglBeat/Lvgl_GetTouchState */
    Remote_ServeForever(); /* 永不返回：TCP 收图块刷屏 + 回传触摸事件 */
}
