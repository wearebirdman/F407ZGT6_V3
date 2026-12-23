#include "remote.h"
#include "lcd.h"
#include "touch.h"
#include "app_objects.h"
#include "cmsis_os.h"
#include "lwip/api.h"
#include "lwip/netif.h"

#include <string.h>

#define REMOTE_RECV_TIMEOUT_MS      10  /* netconn 接收超时（ms）：静止画面时也能周期推送触摸事件 */
#define REMOTE_LWIP_READY_DELAY_MS  100 /* 等待 LwIP 初始化完成轮询间隔（ms） */

/* 单图块最大负载字节数（原始 RGB565） */
#define REMOTE_TILE_MAX_BYTES (REMOTE_TILE_MAX_PIXELS * 2U)

/* 接收缓冲与解码缓冲放 CCMRAM：仅 CPU 读写，不挤占主 SRAM */
static uint8_t s_RxBuf[REMOTE_TILE_MAX_BYTES] __attribute__((section(".ccmram"), aligned(4)));
static uint16_t s_PixelBuf[REMOTE_TILE_MAX_PIXELS] __attribute__((section(".ccmram"), aligned(4)));

/* 流式接收解析状态：TCP 为字节流，包头/负载可能跨多次 netconn_recv */
typedef struct {
    uint8_t  hdr[REMOTE_HDR_SIZE]; /* 包头累积缓冲 */
    uint32_t hdr_len;              /* 已收包头字节数 */
    uint8_t  in_payload;           /* 1 = 正在接收图块负载 */
    uint8_t  flags;                /* 图块标志 */
    uint16_t x;                    /* 图块左上角 X */
    uint16_t y;                    /* 图块左上角 Y */
    uint16_t w;                    /* 图块宽（px） */
    uint16_t h;                    /* 图块高（px） */
    uint32_t pay_need;             /* 负载总字节数 */
    uint32_t pay_got;              /* 已收负载字节数 */
} RemoteRx_t;

/* 读取小端 16 位整数 */
static uint16_t Remote_GetLe16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* 读取小端 32 位整数 */
static uint32_t Remote_GetLe32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 解码并刷写一个图块：RLE 展开或原始 RGB565 拷贝到像素缓冲后写 LCD */
static uint8_t Remote_DrawTile(const RemoteRx_t *rx)
{
    uint32_t total = (uint32_t)rx->w * rx->h;

    if ((rx->flags & REMOTE_TILE_FLAG_RLE) != 0U)
    {
        uint32_t out = 0;

        for (uint32_t i = 0; i < rx->pay_need; i += 4U)
        {
            uint16_t count = Remote_GetLe16(&s_RxBuf[i]);
            uint16_t color = Remote_GetLe16(&s_RxBuf[i + 2U]);

            if (count == 0U || out + count > total)
                return 0;
            for (uint16_t n = 0; n < count; n++)
                s_PixelBuf[out++] = color;
        }
        if (out != total)
            return 0;
    }
    else
    {
        if (rx->pay_need != total * 2U)
            return 0;
        for (uint32_t i = 0; i < total; i++)
            s_PixelBuf[i] = Remote_GetLe16(&s_RxBuf[i * 2U]);
    }

    Lcd_FillBitmap(rx->x, rx->y, rx->w, rx->h, s_PixelBuf);
    return 1;
}

/* 解析并校验包头；返回 0 表示非法包头（关闭连接由 PC 重连重发整帧） */
static uint8_t Remote_ParseHeader(RemoteRx_t *rx)
{
    if (rx->hdr[0] != REMOTE_PKT_TILE)
        return 0;

    rx->flags = rx->hdr[1];
    rx->x = Remote_GetLe16(&rx->hdr[2]);
    rx->y = Remote_GetLe16(&rx->hdr[4]);
    rx->w = Remote_GetLe16(&rx->hdr[6]);
    rx->h = Remote_GetLe16(&rx->hdr[8]);
    rx->pay_need = Remote_GetLe32(&rx->hdr[10]);

    if (rx->w == 0U || rx->h == 0U || rx->w > REMOTE_TILE_SIZE || rx->h > REMOTE_TILE_SIZE ||
        (uint32_t)rx->x + rx->w > LCD_WIDTH || (uint32_t)rx->y + rx->h > LCD_HEIGHT ||
        (uint32_t)rx->w * rx->h > REMOTE_TILE_MAX_PIXELS ||
        rx->pay_need == 0U || rx->pay_need > REMOTE_TILE_MAX_BYTES)
        return 0;

    if ((rx->flags & REMOTE_TILE_FLAG_RLE) != 0U)
    {
        if ((rx->pay_need & 3U) != 0U)
            return 0;
    }
    else if (rx->pay_need != (uint32_t)rx->w * rx->h * 2U)
    {
        return 0;
    }
    return 1;
}

/* 喂入收到的字节流：累积包头/负载，完整图块立即刷屏；返回 0 表示协议错误 */
static uint8_t Remote_Feed(RemoteRx_t *rx, const uint8_t *data, uint32_t len)
{
    while (len > 0U)
    {
        if (rx->in_payload == 0U)
        {
            uint32_t take = REMOTE_HDR_SIZE - rx->hdr_len;
            if (take > len)
                take = len;
            memcpy(&rx->hdr[rx->hdr_len], data, take);
            rx->hdr_len += take;
            data += take;
            len -= take;

            if (rx->hdr_len < REMOTE_HDR_SIZE)
                continue;

            if (!Remote_ParseHeader(rx))
                return 0;
            rx->hdr_len = 0;
            rx->pay_got = 0;
            rx->in_payload = 1;
        }
        else
        {
            uint32_t take = rx->pay_need - rx->pay_got;
            if (take > len)
                take = len;
            memcpy(&s_RxBuf[rx->pay_got], data, take);
            rx->pay_got += take;
            data += take;
            len -= take;

            if (rx->pay_got == rx->pay_need)
            {
                if (!Remote_DrawTile(rx))
                    return 0;
                rx->in_payload = 0;
            }
        }
    }
    return 1;
}

/* 排空触摸队列并逐条写回 PC；返回 0 表示连接已失效 */
static uint8_t Remote_SendTouches(struct netconn *conn)
{
    TouchMsg_t msg;
    uint8_t pkt[REMOTE_HDR_SIZE];
    uint8_t event;

    while (osMessageQueueGet(TouchQueueHandle, &msg, NULL, 0) == osOK)
    {
        if (msg.event == TOUCH_EVENT_PRESS_DOWN)
            event = REMOTE_TOUCH_DOWN;
        else if (msg.event == TOUCH_EVENT_PRESS_HOLD)
            event = REMOTE_TOUCH_MOVE;
        else if (msg.event == TOUCH_EVENT_PRESS_UP)
            event = REMOTE_TOUCH_UP;
        else
            continue;

        uint16_t x = msg.x;
        uint16_t y = msg.y;
        if (x >= LCD_WIDTH)
            x = LCD_WIDTH - 1U;
        if (y >= LCD_HEIGHT)
            y = LCD_HEIGHT - 1U;

        memset(pkt, 0, sizeof(pkt));
        pkt[0] = REMOTE_PKT_TOUCH;
        pkt[1] = event;
        pkt[2] = (uint8_t)(x & 0xFFU);
        pkt[3] = (uint8_t)(x >> 8);
        pkt[4] = (uint8_t)(y & 0xFFU);
        pkt[5] = (uint8_t)(y >> 8);

        if (netconn_write(conn, pkt, sizeof(pkt), NETCONN_COPY) != ERR_OK)
            return 0;
    }
    return 1;
}

/* 单客户端服务循环：收图块刷屏 + 周期推送触摸事件，对端断开或协议错误返回 */
static void Remote_ServeClient(struct netconn *conn)
{
    RemoteRx_t rx;
    struct netbuf *inbuf = NULL;
    void *data = NULL;
    uint16_t data_len = 0;
    TouchMsg_t stale;
    err_t err;

    memset(&rx, 0, sizeof(rx));

    /* 丢弃连接建立前积压的过期触摸事件 */
    while (osMessageQueueGet(TouchQueueHandle, &stale, NULL, 0) == osOK)
    {
    }

    netconn_set_recvtimeout(conn, REMOTE_RECV_TIMEOUT_MS);

    for (;;)
    {
        if (!Remote_SendTouches(conn))
            break;

        err = netconn_recv(conn, &inbuf);
        if (err == ERR_TIMEOUT)
            continue;
        if (err != ERR_OK)
            break;

        uint8_t ok = 1;
        do
        {
            netbuf_data(inbuf, &data, &data_len);
            if (!Remote_Feed(&rx, (const uint8_t *)data, data_len))
            {
                ok = 0;
                break;
            }
        } while (netbuf_next(inbuf) >= 0);
        netbuf_delete(inbuf);
        inbuf = NULL;

        if (!ok)
            break;
    }
}

/* 未连接时显示提示信息 */
static void Remote_ShowWaiting(void)
{
    Lcd_Clear(BLACK);
    Lcd_ShowString(16, 128, LCD_WIDTH - 32, 20, 16, "Waiting for PC...", LGRAY, BLACK);
    Lcd_ShowString(16, 152, LCD_WIDTH - 32, 16, 12, "192.168.1.10:5001", WHITE, BLACK);
}

/* 投屏服务：TCP 服务器，单客户端；服务流程为 等连接 → 收帧刷屏/回传触摸 → 断开重等 */
void Remote_ServeForever(void)
{
    struct netconn *listen_conn = NULL;
    struct netconn *client_conn = NULL;

    /* 等 defaultTask 完成 MX_LWIP_Init：netif_default 就绪即 tcpip 线程可用 */
    while (netif_default == NULL)
        osDelay(REMOTE_LWIP_READY_DELAY_MS);

    for (;;)
    {
        listen_conn = netconn_new(NETCONN_TCP);
        if ((listen_conn != NULL) &&
            (netconn_bind(listen_conn, IP_ADDR_ANY, REMOTE_TCP_PORT) == ERR_OK) &&
            (netconn_listen(listen_conn) == ERR_OK))
            break;

        if (listen_conn != NULL)
            netconn_delete(listen_conn);
        Lcd_Clear(BLACK);
        Lcd_ShowString(16, 150, LCD_WIDTH - 32, 16, 12, "NET INIT FAILED", RED, BLACK);
        osDelay(1000);
    }

    for (;;)
    {
        Remote_ShowWaiting();
        if (netconn_accept(listen_conn, &client_conn) != ERR_OK)
            continue;

        Remote_ServeClient(client_conn);

        netconn_close(client_conn);
        netconn_delete(client_conn);
        client_conn = NULL;
    }
}
