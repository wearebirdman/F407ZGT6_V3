# -*- coding: utf-8 -*-
"""
F407ZGT6_V3 以太网投屏上位机（PC 画面 → MCU LCD，MCU 触摸 → PC 鼠标）

依赖：pip install pillow numpy

用法：
    python screen_mirror.py                          # 连接 192.168.1.10:5000
    python screen_mirror.py --host 192.168.1.10 --fps 10 --rotate 90
    python screen_mirror.py --rotate 270             # 若画面上下颠倒，换 270

工作方式：
    1. 抓取主屏画面，按 --rotate 顺时针旋转后等比缩放，居中贴合 240x320 竖屏
       （多出的空白为黑色），转 RGB565 后按 32x32 图块与上一帧对比，仅发送变化图块。
    2. 图块负载优先 RLE 压缩（[count:u16][color:u16] 重复对），压缩后不变小则发原始数据。
    3. 后台线程接收 MCU 回传的触摸事件，按同一变换逆映射为 PC 坐标并注入鼠标（移动/按下/抬起，
       支持拖动）。画面外的黑边区域触摸会被钳到最近的有效区域。

网络：
    板子静态 IP 192.168.1.10/24；PC 网卡需配同网段地址（如 192.168.1.100/24），
    直连网线或同接交换机/路由器。需先 ping 通 192.168.1.10。

协议（TCP，小端）：
    包头 14 字节：<BBHHHHI  type, flags, x, y, w, h, len
    PC -> MCU  type=1：x,y,w,h 为 LCD 上的图块矩形，len 为负载字节数；
              flags bit0=1 表示 RLE 负载，否则为原始 RGB565（行优先）
    MCU -> PC   type=2：flags=事件（0=按下 1=移动 2=抬起），x,y 为 LCD 坐标，len=0
"""

import argparse
import ctypes
import socket
import struct
import sys
import threading
import time
from ctypes import wintypes

import numpy as np
from PIL import Image, ImageGrab

DEFAULT_HOST = "192.168.1.10"
DEFAULT_PORT = 5000

LCD_W = 240
LCD_H = 320
TILE = 32

HDR_FMT = "<BBHHHHI"
HDR_SIZE = struct.calcsize(HDR_FMT)

PKT_TILE = 1
PKT_TOUCH = 2
FLAG_RLE = 0x01

TOUCH_DOWN = 0
TOUCH_MOVE = 1
TOUCH_UP = 2

# Win32 SendInput 常量
INPUT_MOUSE = 0
MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
MOUSEEVENTF_ABSOLUTE = 0x8000


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", wintypes.LONG),
        ("dy", wintypes.LONG),
        ("mouseData", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class _INPUTUNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT)]


class INPUT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", wintypes.DWORD), ("u", _INPUTUNION)]


def rot_cw(x, y, w, h, k):
    """把 w x h 图中的点 (x,y) 顺时针旋转 k 个 90 度后的坐标。"""
    k %= 4
    if k == 0:
        return x, y
    if k == 1:  # 90 CW
        return h - 1 - y, x
    if k == 2:  # 180
        return w - 1 - x, h - 1 - y
    # 270 CW（90 逆时针）
    return y, w - 1 - x


class Transform:
    """PC 画面 → LCD 240x320 的旋转/缩放/居中变换，以及触摸坐标的逆变换。"""

    def __init__(self, pc_w, pc_h, rotate):
        self.pc_w = pc_w
        self.pc_h = pc_h
        self.k = (rotate // 90) % 4
        if self.k % 2:
            self.rw, self.rh = pc_h, pc_w
        else:
            self.rw, self.rh = pc_w, pc_h

        scale = min(LCD_W / self.rw, LCD_H / self.rh)
        self.sw = max(1, min(LCD_W, int(round(self.rw * scale))))
        self.sh = max(1, min(LCD_H, int(round(self.rh * scale))))
        self.ox = (LCD_W - self.sw) // 2
        self.oy = (LCD_H - self.sh) // 2

    def render(self, img):
        """PIL RGB 图像 → (LCD_H, LCD_W) uint16 RGB565 画布（含黑边）。"""
        if self.k:
            img = img.rotate(-90 * self.k, expand=True)
        img = img.resize((self.sw, self.sh), Image.BILINEAR)

        arr = np.asarray(img, dtype=np.uint16)
        rgb565 = ((arr[..., 0] >> 3) << 11) | ((arr[..., 1] >> 2) << 5) | (arr[..., 2] >> 3)

        canvas = np.zeros((LCD_H, LCD_W), dtype=np.uint16)
        canvas[self.oy:self.oy + self.sh, self.ox:self.ox + self.sw] = rgb565
        return canvas

    def lcd_to_pc(self, lx, ly):
        """LCD 坐标 → PC 屏幕坐标（黑边区域钳位到画面内最近点）。"""
        lx = min(max(lx, self.ox), self.ox + self.sw - 1)
        ly = min(max(ly, self.oy), self.oy + self.sh - 1)

        rx = int((lx - self.ox) * self.rw / self.sw)
        ry = int((ly - self.oy) * self.rh / self.sh)
        rx = min(max(rx, 0), self.rw - 1)
        ry = min(max(ry, 0), self.rh - 1)

        # 逆变换：对旋转后的坐标再做 (4-k) 个 90 度顺时针旋转
        return rot_cw(rx, ry, self.rw, self.rh, (4 - self.k) % 4)


def encode_frame(canvas, prev):
    """按 32x32 图块对比上一帧，生成需要发送的图块协议字节流。"""
    parts = []
    for ty in range(0, LCD_H, TILE):
        for tx in range(0, LCD_W, TILE):
            w = min(TILE, LCD_W - tx)
            h = min(TILE, LCD_H - ty)
            tile = canvas[ty:ty + h, tx:tx + w]

            if prev is not None and np.array_equal(tile, prev[ty:ty + h, tx:tx + w]):
                continue

            raw = tile.astype("<u2").tobytes()

            # RLE：[count:u16][color:u16] 重复对，count 为连续相同像素数
            pix = tile.ravel()
            starts = np.concatenate(([0], np.flatnonzero(pix[1:] != pix[:-1]) + 1))
            if len(starts) * 4 < len(raw):
                ends = np.concatenate((starts[1:], [len(pix)]))
                counts = (ends - starts).astype("<u2")
                colors = pix[starts].astype("<u2")
                rle = np.empty(len(starts) * 2, dtype="<u2")
                rle[0::2] = counts
                rle[1::2] = colors
                payload = rle.tobytes()
                flags = FLAG_RLE
            else:
                payload = raw
                flags = 0

            parts.append(struct.pack(HDR_FMT, PKT_TILE, flags, tx, ty, w, h, len(payload)))
            parts.append(payload)

    return b"".join(parts)


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("MCU closed connection")
        buf.extend(chunk)
    return bytes(buf)


class MouseInjector:
    """通过 Win32 SendInput 注入鼠标移动/左键事件。"""

    def __init__(self):
        self.user32 = ctypes.windll.user32
        self.sw = max(1, self.user32.GetSystemMetrics(0))
        self.sh = max(1, self.user32.GetSystemMetrics(1))
        self._down = False
        self._lock = threading.Lock()

    def _abs(self, x, y):
        ax = int(round(x * 65535 / max(1, self.sw - 1)))
        ay = int(round(y * 65535 / max(1, self.sh - 1)))
        return min(65535, max(0, ax)), min(65535, max(0, ay))

    def _send(self, flags, dx=0, dy=0):
        inp = INPUT()
        inp.type = INPUT_MOUSE
        inp.mi.dx = dx
        inp.mi.dy = dy
        inp.mi.mouseData = 0
        inp.mi.dwFlags = flags
        inp.mi.time = 0
        inp.mi.dwExtraInfo = 0
        self.user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(INPUT))

    def move(self, x, y):
        ax, ay = self._abs(x, y)
        self._send(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, ax, ay)

    def left_down(self):
        with self._lock:
            if not self._down:
                self._send(MOUSEEVENTF_LEFTDOWN)
                self._down = True

    def left_up(self):
        with self._lock:
            if self._down:
                self._send(MOUSEEVENTF_LEFTUP)
                self._down = False

    def release(self):
        self.left_up()


def touch_rx_loop(sock, ctx, lock, stop, injector):
    """后台接收 MCU 触摸事件并注入鼠标；连接异常时 shutdown 唤醒发送线程。"""
    try:
        while not stop.is_set():
            hdr = recv_exact(sock, HDR_SIZE)
            ptype, flags, x, y, _w, _h, length = struct.unpack(HDR_FMT, hdr)

            if ptype != PKT_TOUCH:
                if length:
                    recv_exact(sock, length)
                continue

            with lock:
                tf = ctx["transform"]
            if tf is None:
                continue

            px, py = tf.lcd_to_pc(x, y)
            if flags == TOUCH_DOWN:
                injector.move(px, py)
                injector.left_down()
            elif flags == TOUCH_MOVE:
                injector.move(px, py)
            elif flags == TOUCH_UP:
                injector.move(px, py)
                injector.left_up()
    except (OSError, ConnectionError):
        pass
    finally:
        injector.release()
        if not stop.is_set():
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def stream_once(args, injector, lock_enable):
    """连接一次并持续投屏，返回断开原因。"""
    sock = socket.create_connection((args.host, args.port), timeout=3.0)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    sock.settimeout(None)
    print(f"[*] 已连接 {args.host}:{args.port}，开始投屏（Ctrl+C 退出）")

    ctx = {"transform": None}
    stop = threading.Event()
    rx_thread = threading.Thread(
        target=touch_rx_loop, args=(sock, ctx, lock_enable, stop, injector), daemon=True
    )
    rx_thread.start()

    frame_period = 1.0 / max(1.0, args.fps)
    prev = None
    try:
        while not stop.is_set():
            t0 = time.perf_counter()

            img = ImageGrab.grab()
            if img.mode != "RGB":
                img = img.convert("RGB")

            tf = Transform(img.width, img.height, args.rotate)
            with lock_enable:
                ctx["transform"] = tf

            canvas = tf.render(img)
            data = encode_frame(canvas, prev)
            prev = canvas
            if data:
                sock.sendall(data)

            dt = time.perf_counter() - t0
            if dt < frame_period:
                time.sleep(frame_period - dt)
    finally:
        stop.set()
        with lock_enable:
            ctx["transform"] = None
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        sock.close()
        rx_thread.join(timeout=1.0)
        injector.release()


def main():
    parser = argparse.ArgumentParser(description="F407 PC screen mirror over Ethernet")
    parser.add_argument("--host", default=DEFAULT_HOST, help=f"MCU IP（默认 {DEFAULT_HOST}）")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"TCP 端口（默认 {DEFAULT_PORT}）")
    parser.add_argument("--fps", type=float, default=10.0, help="目标帧率上限（默认 10）")
    parser.add_argument(
        "--rotate",
        type=int,
        default=90,
        choices=[0, 90, 180, 270],
        help="PC 画面顺时针旋转角度后再缩放贴合 240x320（默认 90；上下颠倒可改 270）",
    )
    args = parser.parse_args()

    # 高 DPI：保证抓屏像素与鼠标绝对坐标使用同一物理分辨率
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(2)
    except Exception:
        try:
            ctypes.windll.user32.SetProcessDPIAware()
        except Exception:
            pass

    injector = MouseInjector()
    lock_enable = threading.Lock()

    try:
        while True:
            try:
                stream_once(args, injector, lock_enable)
                print("[*] 连接已断开，重试中...")
            except OSError as e:
                print(f"[!] 连接/发送失败：{e}，1 秒后重试...")
            time.sleep(1.0)
    except KeyboardInterrupt:
        print("\n[*] 已退出")
    return 0


if __name__ == "__main__":
    sys.exit(main())
