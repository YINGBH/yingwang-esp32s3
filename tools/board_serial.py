"""board_serial.py — 健壮的板子串口助手

解决的问题：
1. 设备复位/烧录时 USB 重新枚举，COM3 会消失再出现 —— 自动等待、自动重连
2. 打开串口时 DTR/RTS 变化会触发 USB 复位 —— 打开后立即拉低
3. 断线后读写抛异常 —— 统一重试

用法：
    from board_serial import Board
    b = Board()                 # 自动找 USB 串口（默认优先 COM3）
    b.ensure()                  # 等待端口可用
    b.send("GET")               # 发命令
    txt = b.log(20)             # 采集 20 秒原始日志
    d = b.get_json()            # 发 GET 并解析最后的 @{...}
"""
import json
import time

import serial
import serial.tools.list_ports

PREFER = "COM3"
BAUD = 115200


def find_usb_port(prefer=PREFER):
    """找一个 USB 串口（排除蓝牙串口）。优先 prefer。"""
    ports = list(serial.tools.list_ports.comports())
    for p in ports:
        if (p.device or "").upper() == prefer.upper():
            return p.device
    for p in ports:
        desc = (p.description or "") + " " + (p.hwid or "")
        if "BTHENUM" in desc.upper() or "蓝牙" in desc:
            continue
        if "USB" in desc.upper():
            return p.device
    return None


class Board:
    def __init__(self, port=None, baud=BAUD):
        self.port = port
        self.baud = baud
        self.s = None
        self._buf = bytearray()

    # ---------- 连接管理 ----------
    def _open(self):
        s = serial.Serial()
        s.port = self.port
        s.baudrate = self.baud
        s.timeout = 0.05
        s.write_timeout = 5
        s.dsrdtr = False
        s.rtscts = False
        s.open()
        # 关键：打开后立刻拉低，避免 DTR/RTS 变化把板子复位
        try:
            s.setDTR(False)
            s.setRTS(False)
        except Exception:
            pass
        self.s = s

    def ensure(self, timeout=40):
        """确保端口已打开；端口不存在就等它出现（复位后常见）。"""
        if self.s and self.s.is_open:
            return True
        end = time.time() + timeout
        while time.time() < end:
            p = self.port or find_usb_port()
            if p:
                self.port = p
                try:
                    self._open()
                    return True
                except Exception:
                    time.sleep(0.4)
            else:
                time.sleep(0.4)
        return False

    def close(self):
        if self.s:
            try:
                self.s.close()
            except Exception:
                pass
            self.s = None

    def _read_into_buf(self, sec):
        """把串口数据读进内部缓冲。"""
        end = time.time() + sec
        while time.time() < end:
            try:
                n = self.s.in_waiting
                if n:
                    self._buf.extend(self.s.read(n))
                else:
                    time.sleep(0.03)
            except Exception:
                time.sleep(0.2)

    # ---------- 读写 ----------
    def send(self, cmd, wait=1.6, retry=True):
        """发一条命令并返回这段时间收到的文本。"""
        if not self.ensure():
            return ""
        try:
            self.s.reset_input_buffer()
        except Exception:
            pass
        start = len(self._buf)
        try:
            self.s.write((cmd + "\n").encode())
        except Exception:
            if retry:
                self.close()
                if self.ensure() and self.s:
                    self.s.write((cmd + "\n").encode())
        self._read_into_buf(wait)
        return bytes(self._buf[start:]).decode("utf-8", "replace")

    def log(self, sec=20):
        """采集纯日志。"""
        if not self.ensure():
            return ""
        start = len(self._buf)
        self._read_into_buf(sec)
        return bytes(self._buf[start:]).decode("utf-8", "replace")

    def get_json(self):
        """发 GET 并解析最后一段 @{...}。"""
        seg = self.send("GET", 2.4)
        i = seg.rfind('@{"ok"')
        if i < 0:
            return None
        j = seg.find("\n", i)
        try:
            return json.loads(seg[i:(j if j > 0 else len(seg))][1:])
        except Exception:
            return None

    # ---------- 便利封装 ----------
    def set(self, key, val=""):
        return self.send("SET %s=%s" % (key, val), 1.5)

    def get(self, key, default=None):
        d = self.get_json() or {}
        return (d.get("cfg") or {}).get(key, default)

    def state(self):
        d = self.get_json() or {}
        return "%s | %s | %s" % (d.get("state"), d.get("ssid"), d.get("ip"))


if __name__ == "__main__":
    b = Board()
    if not b.ensure(20):
        print("未找到 USB 串口")
        raise SystemExit(1)
    print("port =", b.port)
    d = b.get_json() or {}
    print("version=%s state=%s ssid=%s ip=%s rssi=%s" % (
        d.get("version"), d.get("state"), d.get("ssid"), d.get("ip"), d.get("rssi")))
    c = d.get("cfg") or {}
    print("lat=%r lon=%r static_ip=%r" % (c.get("lat"), c.get("lon"), c.get("static_ip")))
    b.close()