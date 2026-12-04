# -*- coding: utf-8 -*-
"""
ESP-12S 透传上位机（TCP Server）

用途：PC 开热点，板子（ESP-12S）主动连上来，本程序当服务器收发字节流。
配套固件：task/Core/Src/Communication/ESP12S.c
          - ESP_SRV_IP   = 192.168.137.1（Windows 移动热点默认 PC 地址）
          - ESP_SRV_PORT = 9000

三种用法：
  1) 命令模式（ESP_AUTO_PASSTHRU = 0）：收到的每行是 AT 响应，看文本即可
  2) 透传回环（ESP_AUTO_PASSTHRU = 1，固件当前状态）：发什么回什么
  3) OTA 传输：下一步接分块协议

只依赖 Python 标准库 + tkinter（官方安装包的 Python 3.12 自带）。
"""

import os
import queue
import socket
import struct
import sys
import threading
import time
import zlib
import tkinter as tk
from tkinter import ttk, messagebox, filedialog

DEFAULT_PORT = 9000
MAX_LINES = 2000          # 接收区最多保留行数，超出从头删，防止内存无限涨
PUMP_MS = 50              # 主线程刷接收区的间隔（毫秒）
STAT_MS = 1000            # 统计刷新间隔（毫秒）

LOG_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "esp_tcp_console.log")

# ============================================================================
# OTA 分块协议（必须与 Core/Inc/Communication/ESP_OTA.h 完全一致）
#   帧：[AA][55][cmd][seq_lo][seq_hi][len_lo][len_hi][payload...][crc16_lo][crc16_hi]
#   crc16 覆盖 cmd..payload 末尾，算法 CRC-16/CCITT-FALSE（poly 0x1021, init 0xFFFF）
#   应答：ACK = 06 seq_lo seq_hi ；NAK = 15 seq_lo seq_hi errcode
# ============================================================================
OTA_SYNC1 = 0xAA
OTA_SYNC2 = 0x55
OTA_CMD_START = 0x01
OTA_CMD_DATA = 0x02
OTA_CMD_END = 0x03
OTA_CMD_HEARTBEAT = 0x7F
OTA_HEARTBEAT_ACK = 0x7E
OTA_ACK = 0x06
OTA_NAK = 0x15
OTA_SEQ_CTRL = 0xFFFF
OTA_BLOCK = 1024

OTA_ERR_NAME = {1: "CRC16 错", 2: "长度非法", 3: "写 Flash 失败", 4: "CRC32 校验失败", 5: "状态错"}


class OtaError(Exception):
    pass


def _crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE，与 MCU 端 crc16_upd() 必须逐位一致。"""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc



def _hexdump(data: bytes) -> str:
    """字节转十六进制文本，每 16 字节一行，方便比对固件数据。"""
    if not data:
        return ""
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append(" ".join("%02X" % b for b in chunk))
    return "\n".join(lines)


def _as_text(data: bytes) -> str:
    """按 latin-1 解码，保证任何字节都不丢；可打印字符原样，其余显示为点。"""
    out = []
    for b in data:
        if b == 0x0A:            # \n
            out.append("\n")
        elif b == 0x0D:          # \r 直接丢掉，避免 Windows 下变成空行
            continue
        elif 0x20 <= b <= 0x7E or b >= 0xA0:
            out.append(chr(b))
        else:
            out.append(".")
    return "".join(out)


class App:
    def __init__(self, root):
        self.root = root
        self.root.title("ESP-12S 透传上位机  ·  TCP Server")
        self.root.geometry("920x740")
        self.root.minsize(760, 580)

        self.q = queue.Queue()          # 工作线程 -> UI 线程
        self.srv = None                 # 监听 socket
        self.client = None              # 已连接的 socket
        self.listening = False
        self.thread = None
        self.send_lock = threading.Lock()

        self.rx_total = 0
        self.tx_total = 0
        self.rx_rate = 0
        self.tx_rate = 0
        self._last_rx = 0
        self._last_tx = 0
        self._last_stat = time.time()

        # ---- OTA 状态 ----
        self.ota_mode = False           # True 时接收线程把数据丢进 ack_q，不当普通数据显示
        self.ack_q = queue.Queue()
        self.rx_filter_buf = bytearray()
        self.fw_path = None
        self.ota_busy = False

        self._build_ui()

        # 关窗时先停线程，否则 recv/accept 还挂着会拖住进程退出
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

        self.root.after(PUMP_MS, self._pump)
        self.root.after(STAT_MS, self._refresh_stats)

    # ------------------------------------------------------------------ UI
    def _build_ui(self):
        try:
            ttk.Style().theme_use("vista")
        except tk.TclError:
            pass

        # ---- 顶部：端口 + 监听 ----
        top = ttk.Frame(self.root, padding=(12, 10, 12, 4))
        top.pack(fill="x")

        ttk.Label(top, text="监听端口").pack(side="left")
        self.port_var = tk.StringVar(value=str(DEFAULT_PORT))
        self.port_entry = ttk.Entry(top, textvariable=self.port_var, width=8)
        self.port_entry.pack(side="left", padx=(6, 10))

        self.btn_listen = ttk.Button(top, text="开始监听", command=self.toggle_listen, width=10)
        self.btn_listen.pack(side="left")

        self.status_var = tk.StringVar(value="未监听")
        ttk.Label(top, textvariable=self.status_var, foreground="#5F5E5A").pack(side="left", padx=12)

        ttk.Label(top, text="板子应连到 192.168.137.1:%s" % DEFAULT_PORT,
                  foreground="#888780").pack(side="right")

        # ---- 中部：接收区 ----
        mid = ttk.Frame(self.root, padding=(12, 4))
        mid.pack(fill="both", expand=True)

        bar = ttk.Frame(mid)
        bar.pack(fill="x", pady=(0, 4))

        self.hex_show = tk.BooleanVar(value=False)
        ttk.Checkbutton(bar, text="HEX 显示", variable=self.hex_show,
                        command=self.redraw).pack(side="left")
        self.autoscroll = tk.BooleanVar(value=True)
        ttk.Checkbutton(bar, text="自动滚屏", variable=self.autoscroll).pack(side="left", padx=10)
        self.show_time = tk.BooleanVar(value=True)
        ttk.Checkbutton(bar, text="时间戳", variable=self.show_time).pack(side="left")

        ttk.Button(bar, text="清空", command=self.clear_rx, width=8).pack(side="right")

        wrap = ttk.Frame(mid)
        wrap.pack(fill="both", expand=True)

        self.txt = tk.Text(wrap, wrap="char", font=("Consolas", 11),
                           bg="#FFFFFF", fg="#1A1A1A", relief="solid",
                           borderwidth=1, padx=6, pady=4, insertwidth=0)
        sb = ttk.Scrollbar(wrap, orient="vertical", command=self.txt.yview)
        self.txt.configure(yscrollcommand=sb.set)
        self.txt.pack(side="left", fill="both", expand=True)
        sb.pack(side="right", fill="y")
        self.txt.configure(state="disabled")

        # 原始接收记录（HEX 显示切换要重画，所以留一份字节缓冲）
        self.rx_log = []   # [(timestamp_str, bytes, is_tx)]

        # ---- 下部：发送区 ----
        bot = ttk.Frame(self.root, padding=(12, 4, 12, 8))
        bot.pack(fill="x")

        left = ttk.Frame(bot)
        left.pack(side="left", fill="both", expand=True)

        self.entry = tk.Text(left, height=3, font=("Consolas", 11),
                             relief="solid", borderwidth=1, padx=6, pady=4)
        self.entry.pack(fill="both", expand=True)
        self.entry.bind("<Control-Return>", lambda e: (self.on_send(), "break")[1])

        right = ttk.Frame(bot)
        right.pack(side="right", fill="y", padx=(10, 0))

        ttk.Button(right, text="发送  (Ctrl+Enter)", command=self.on_send, width=18).pack(fill="x")
        self.add_crlf = tk.BooleanVar(value=True)
        ttk.Checkbutton(right, text="追加 \\r\\n", variable=self.add_crlf).pack(anchor="w", pady=(8, 0))
        self.hex_send = tk.BooleanVar(value=False)
        ttk.Checkbutton(right, text="HEX 发送", variable=self.hex_send).pack(anchor="w")

        # ---- OTA 固件发送栏 ----
        ota = ttk.Frame(self.root, padding=(12, 0, 12, 8))
        ota.pack(fill="x")

        ttk.Button(ota, text="选择 .bin", command=self.pick_fw, width=10).pack(side="left")

        self.fw_var = tk.StringVar(value="未选择固件")
        ttk.Label(ota, textvariable=self.fw_var, foreground="#5F5E5A",
                  width=34, anchor="w").pack(side="left", padx=(8, 6))

        self.btn_ota = ttk.Button(ota, text="发送固件", command=self.start_ota,
                                  width=10, state="disabled")
        self.btn_ota.pack(side="left")

        self.pb = ttk.Progressbar(ota, orient="horizontal", length=220, mode="determinate")
        self.pb.pack(side="left", padx=10)

        self.ota_var = tk.StringVar(value="")
        ttk.Label(ota, textvariable=self.ota_var, foreground="#5F5E5A").pack(side="left")

        # ---- 底部状态栏 ----
        st = ttk.Frame(self.root, padding=(12, 0, 12, 8))
        st.pack(fill="x")
        self.stat_var = tk.StringVar(value="RX 0 B    TX 0 B")
        ttk.Label(st, textvariable=self.stat_var, foreground="#5F5E5A").pack(side="left")

    # ------------------------------------------------------------- 监听控制
    def toggle_listen(self):
        if self.listening:
            self.stop_listen()
        else:
            self.start_listen()

    def start_listen(self):
        try:
            port = int(self.port_var.get().strip())
            if not (1 <= port <= 65535):
                raise ValueError
        except ValueError:
            messagebox.showwarning("端口不对", "端口要是 1~65535 的整数。")
            return

        try:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("0.0.0.0", port))
            srv.listen(1)
        except OSError as e:
            messagebox.showerror("监听失败",
                                 "端口 %d 起不来：%s\n\n常见原因：端口被占用，或防火墙拦截。"
                                 % (port, e))
            return

        self.srv = srv
        self.listening = True
        self.btn_listen.configure(text="停止监听")
        self.port_entry.configure(state="disabled")
        self.status_var.set("正在监听 %d，等待板子连入…" % port)

        self.thread = threading.Thread(target=self._listen_loop, daemon=True)
        self.thread.start()

    def stop_listen(self):
        self.listening = False
        for s in (self.client, self.srv):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        self.client = None
        self.srv = None
        self.btn_listen.configure(text="开始监听")
        self.port_entry.configure(state="normal")
        self.status_var.set("已停止")

    # ------------------------------------------------------------- 网络线程
    def _listen_loop(self):
        """一个线程干两件事：accept，然后循环 recv。
        板子掉线后自动回到 accept，不用手动点，方便反复测试。"""
        while self.listening:
            try:
                self.srv.settimeout(0.5)
                conn, addr = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            conn.settimeout(0.5)
            self.client = conn
            self.q.put(("status", "已连接  %s:%d" % (addr[0], addr[1])))
            next_heartbeat = time.monotonic() + 2.0

            while self.listening:
                try:
                    data = conn.recv(4096)
                except socket.timeout:
                    data = None
                except OSError:
                    break

                if data == b"":
                    break
                if data:
                    if self.ota_mode:
                        self.ack_q.put(data)   # OTA 期间收到的字节是 ACK/NAK，不当数据显示
                    else:
                        visible = self._without_heartbeat_ack(data)
                        if visible:
                            self.q.put(("rx", visible))

                if time.monotonic() >= next_heartbeat:
                    try:
                        self._send_socket(conn, self._make_frame(
                            OTA_CMD_HEARTBEAT, OTA_SEQ_CTRL, b""))
                    except OSError:
                        break
                    next_heartbeat = time.monotonic() + 2.0

            try:
                conn.close()
            except OSError:
                pass
            self.client = None
            if self.listening:
                self.q.put(("status", "连接断开，等待重连…"))

    # --------------------------------------------------------------- 发送
    def on_send(self):
        raw = self.entry.get("1.0", "end-1c")
        if not raw:
            return

        if self.hex_send.get():
            try:
                data = bytes(int(x, 16) for x in raw.replace(",", " ").split())
            except ValueError:
                messagebox.showwarning("HEX 格式不对",
                                       "HEX 发送只认十六进制字节，例如：\nAA 55 01 00 04 00")
                return
        else:
            data = raw.encode("utf-8")
            if self.add_crlf.get():
                data += b"\r\n"

        if self.client is None:
            messagebox.showinfo("还没连上", "板子还没连进来，先等 [已连接] 再发。")
            return

        try:
            self._send_socket(self.client, data)
        except OSError as e:
            messagebox.showerror("发送失败", "连接已断：%s" % e)
            return

        self.tx_total += len(data)
        self._append_line(time.strftime("%H:%M:%S"), data, True)

    # ------------------------------------------------------------ OTA
    def pick_fw(self):
        p = filedialog.askopenfilename(
            title="选择固件 (.bin)",
            filetypes=[("BIN 文件", "*.bin"), ("所有文件", "*.*")])
        if not p:
            return
        self.fw_path = p
        try:
            size = os.path.getsize(p)
        except OSError:
            size = 0
        self.fw_var.set("%s  (%d B)" % (os.path.basename(p), size))
        self.btn_ota.configure(state="normal" if self.client else "disabled")

    def _wait_client(self, timeout):
        """等一个连接出现（板子主动 CIPSTART 连进来）。"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.client is not None:
                return True
            time.sleep(0.05)
        return False

    def _enter_ota_mode(self):
        """检查当前连接是否可以直接发固件帧。

        ★ 2026-12-04 改：OTA 入口已经搬到 MQTT。

        以前：板子平时挂在 CIPMODE=0 的命令链路上，上位机往这条 TCP
              发一行 "OTA"，板子 CIPCLOSE 掉再以 CIPMODE=1 重连，
              新连进来的那条才是透传。

        现在：MQTT 收到 "ota" → 板子主动断开 broker → CIPSTART 到本机
              9000 → 直接以 CIPMODE=1 连进来。也就是上位机看到的这条
              连接【本来就是透传连接】，既不需要、也无法再切换一次。

        为什么旧做法现在有害：透传态下串口是纯数据管道，这里发出去的
        "OTA\\r\\n" 会直接进 ESP_OTA_Feed()，帧头不是 AA55 就被丢弃；
        板子不会断开，于是白等 10 秒超时、报"没能让板子进入透传"
        —— 2026-12-04 那次卡住就是这个原因。
        """
        if self.client is None:
            self.q.put(("ota_msg", "没有连接：先在 MQTT 发 ota，等板子主动连进来"))
            return False

        self.q.put(("ota_msg", "已是透传链路（MQTT 触发），直接发 START"))
        return True

    def start_ota(self):
        if self.ota_busy:
            return
        if self.client is None:
            messagebox.showinfo("还没连上",
                                "板子还没连进来。\n\n给板子复位一次，它会自动连到本机 9000，"
                                "然后在状态栏看到【已连接】再点发送。")
            return
        if not self.fw_path:
            messagebox.showinfo("没选固件", "先点【选择 .bin】。")
            return

        self.ota_busy = True
        self.btn_ota.configure(state="disabled")
        self.pb["value"] = 0
        self.ota_var.set("准备中...")
        self.ota_mode = True      # 接收线程切到 ACK 模式，收到的字节不再显示

        threading.Thread(target=self._ota_worker, args=(self.fw_path,),
                         daemon=True).start()

    def _ota_worker(self, path):
        try:
            with open(path, "rb") as f:
                fw = f.read()
        except OSError as e:
            self._ota_end("读取失败: %s" % e)
            return

        size = len(fw)
        if size == 0:
            self._ota_end("文件是空的")
            return

        # ★ 先让板子切到透传模式，否则后面发的帧只会被当 +IPD 丢掉
        if not self._enter_ota_mode():
            self._ota_end("没能让板子进入透传")
            return

        crc = zlib.crc32(fw) & 0xFFFFFFFF
        nblk = (size + OTA_BLOCK - 1) // OTA_BLOCK
        self.q.put(("ota_msg", "START  %d B  crc32=%08X" % (size, crc)))

        try:
            # ---- START：板上要擦 ~80 个扇区（每个约 45ms），给 35 秒 ----
            payload = struct.pack("<IIII", size, crc, 0x00020000, int(time.time()))
            self._send_frame(OTA_CMD_START, OTA_SEQ_CTRL, payload)
            if not self._wait_ack(OTA_SEQ_CTRL, 35.0):
                self._ota_end("START 无响应（擦除超时？）")
                return

            # ---- DATA：停等协议，每块等到 ACK 才发下一块 ----
            for i in range(nblk):
                chunk = fw[i * OTA_BLOCK:(i + 1) * OTA_BLOCK]
                if not self._send_block(i, chunk):
                    self._ota_end("块 %d 连续 3 次失败" % i)
                    return
                self.q.put(("ota_pct", (i + 1, nblk)))

            # ---- END：板上要从 W25 读回 300 多 KB 重算 CRC32，给 20 秒 ----
            self.q.put(("ota_msg", "END 校验中..."))
            self._send_frame(OTA_CMD_END, OTA_SEQ_CTRL, b"")
            if not self._wait_ack(OTA_SEQ_CTRL, 20.0):
                self._ota_end("END 无响应或 CRC32 校验失败")
                return

            self._ota_end("完成  %d 字节  CRC32=%08X" % (size, crc))
        except OtaError as e:
            self._ota_end("板上报错：%s" % e)
        except OSError as e:
            self._ota_end("网络断开：%s" % e)

    def _send_block(self, seq, chunk):
        """发一块，最多重试 3 次。True = 收到 ACK。"""
        for attempt in range(3):
            self._send_frame(OTA_CMD_DATA, seq, chunk)
            if self._wait_ack(seq, 5.0):
                return True
            self.q.put(("ota_msg", "块 %d 第 %d 次重试" % (seq, attempt + 1)))
        return False

    @staticmethod
    def _make_frame(cmd, seq, payload):
        body = struct.pack("<BHH", cmd, seq, len(payload)) + payload
        return b"\xAA\x55" + body + struct.pack("<H", _crc16(body))

    def _without_heartbeat_ack(self, data):
        self.rx_filter_buf.extend(data)
        heartbeat_ack = b"\xAA\x55\x7E\xFF\xFF\x00\x00"
        while True:
            index = self.rx_filter_buf.find(heartbeat_ack)
            if index >= 0 and len(self.rx_filter_buf) >= index + 9:
                del self.rx_filter_buf[index:index + 9]
                continue

            keep = 0
            for size in range(1, min(len(heartbeat_ack), len(self.rx_filter_buf) + 1)):
                if self.rx_filter_buf.endswith(heartbeat_ack[:size]):
                    keep = size
            visible_len = len(self.rx_filter_buf) - keep
            visible = bytes(self.rx_filter_buf[:visible_len])
            del self.rx_filter_buf[:visible_len]
            return visible

    def _send_socket(self, conn, data):
        with self.send_lock:
            conn.sendall(data)
        self.tx_total += len(data)

    def _send_frame(self, cmd, seq, payload):
        self._send_socket(self.client, self._make_frame(cmd, seq, payload))

    def _wait_ack(self, seq, timeout):
        """在 ack_q 里等 seq 对应的 ACK。收到 NAK 直接抛 OtaError。"""
        buf = b""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                buf += self.ack_q.get(timeout=0.1)
            except queue.Empty:
                continue
            while len(buf) >= 3:
                if buf[0] == OTA_SYNC1:
                    if len(buf) < 2:
                        break
                    if buf[1] == OTA_SYNC2:
                        if len(buf) < 9:
                            break
                        if buf[2:7] == b"\x7E\xFF\xFF\x00\x00":
                            buf = buf[9:]
                            continue
                    buf = buf[1:]
                    continue
                if buf[0] == OTA_ACK:
                    rseq = buf[1] | (buf[2] << 8)
                    buf = buf[3:]
                    if rseq == seq:
                        return True
                    continue
                if buf[0] == OTA_NAK:
                    if len(buf) < 4:
                        break
                    rseq = buf[1] | (buf[2] << 8)
                    err = buf[3]
                    buf = buf[4:]
                    raise OtaError("NAK seq=%d %s" % (
                        rseq, OTA_ERR_NAME.get(err, "err=%d" % err)))
                buf = buf[1:]        # 未知字节，滑动一个字节重新对齐
        return False

    def _ota_end(self, msg):
        self.ota_mode = False
        # 清掉 ACK 残留，否则下一次 OTA 会读到上一轮的旧应答
        while True:
            try:
                self.ack_q.get_nowait()
            except queue.Empty:
                break
        self.q.put(("ota_done", msg))

    # --------------------------------------------------------- UI 刷新
    def _pump(self):
        try:
            while True:
                kind, payload = self.q.get_nowait()
                if kind == "rx":
                    self.rx_total += len(payload)
                    self._append_line(time.strftime("%H:%M:%S"), payload, False)
                elif kind == "status":
                    self.status_var.set(payload)
                    # 固件已选 + 已连接 -> 允许点发送
                    if self.fw_path and self.client and not self.ota_busy:
                        self.btn_ota.configure(state="normal")
                elif kind == "ota_pct":
                    done, total = payload
                    self.pb["maximum"] = total
                    self.pb["value"] = done
                    self.ota_var.set("%d / %d 块" % (done, total))
                elif kind == "ota_msg":
                    self.ota_var.set(payload)
                elif kind == "ota_done":
                    self.ota_busy = False
                    self.btn_ota.configure(state="normal" if self.client else "disabled")
                    self.ota_var.set(payload)
        except queue.Empty:
            pass

        self.root.after(PUMP_MS, self._pump)

    def _format(self, ts, data: bytes, is_tx: bool) -> str:
        tag = "TX" if is_tx else "RX"
        if self.show_time.get():
            head = "[%s %s %5dB] " % (ts, tag, len(data))
        else:
            head = "[%s %dB] " % (tag, len(data))
        body = _hexdump(data) if self.hex_show.get() else _as_text(data)
        if not body.endswith("\n"):
            body += "\n"
        return head + body

    def _append_line(self, ts, data: bytes, is_tx: bool):
        """增量追加。每 50ms 全量重画会在大流量时卡死界面，所以平时只追加。"""
        self.rx_log.append((ts, data, is_tx))

        self.txt.configure(state="normal")
        self.txt.insert("end", self._format(ts, data, is_tx))

        total = int(self.txt.index("end-1c").split(".")[0])
        if total > MAX_LINES:
            self.txt.delete("1.0", "%d.0" % (total - MAX_LINES + 1))

        self.txt.configure(state="disabled")
        if self.autoscroll.get():
            self.txt.see("end")

        if len(self.rx_log) > MAX_LINES * 2:
            del self.rx_log[:len(self.rx_log) - MAX_LINES]

    def redraw(self):
        """全量重画。只在切换 HEX / 时间戳时用。"""
        self.txt.configure(state="normal")
        self.txt.delete("1.0", "end")
        self.txt.insert("1.0", "".join(
            self._format(*item) for item in self.rx_log[-MAX_LINES:]))
        self.txt.configure(state="disabled")
        if self.autoscroll.get():
            self.txt.see("end")

    def clear_rx(self):
        self.rx_log.clear()
        self.txt.configure(state="normal")
        self.txt.delete("1.0", "end")
        self.txt.configure(state="disabled")

    def _refresh_stats(self):
        now = time.time()
        dt = now - self._last_stat
        if dt > 0:
            self.rx_rate = (self.rx_total - self._last_rx) / dt
            self.tx_rate = (self.tx_total - self._last_tx) / dt
        self._last_rx = self.rx_total
        self._last_tx = self.tx_total
        self._last_stat = now

        self.stat_var.set(
            "RX %d B (%.1f KB/s)    TX %d B (%.1f KB/s)"
            % (self.rx_total, self.rx_rate / 1024.0,
               self.tx_total, self.tx_rate / 1024.0)
        )
        self.root.after(STAT_MS, self._refresh_stats)

    def on_close(self):
        self.listening = False
        for s in (self.client, self.srv):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        self.root.destroy()


def main():
    root = tk.Tk()
    App(root)

    # 自检模式：建完界面立刻退出，用来在没有人工点击的情况下验证 UI 能起来
    if "--selftest" in sys.argv:
        root.after(400, root.destroy)

    root.mainloop()


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        msg = traceback.format_exc()
        try:
            with open(LOG_PATH, "w", encoding="utf-8") as f:
                f.write(msg)
        except OSError:
            pass
        # pythonw 没有控制台，异常只能这样让人看见
        try:
            r = tk.Tk()
            r.withdraw()
            messagebox.showerror("上位机启动失败", msg + "\n\n已写入 " + LOG_PATH)
            r.destroy()
        except Exception:
            pass
        raise
