#include "lcd_task.h"
#include "lcd.h"
#include "remote.h"
#include "touch_task.h"

/* LCD 初始化完成标志：置位后触摸任务才可独占屏幕做首次校准 */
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

    Remote_ServeForever(); /* 永不返回：TCP 收图块刷屏 + 回传触摸事件 */
}
