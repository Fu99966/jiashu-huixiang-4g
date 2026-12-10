#!/usr/bin/env python3
"""Local web management console for Elder-Box Dual-Board (NUCLEO-F413ZH + QADP-EC200U)."""

from collections import deque
from datetime import datetime, timezone, timedelta
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import re
import threading
import time
import serial
import serial.tools.list_ports

TZ_CN = timezone(timedelta(hours=8))
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_MCU_PORT = os.environ.get("ELDER_MCU_PORT", "COM26")
DEFAULT_AT_PORT = os.environ.get("ELDER_AT_PORT", "COM30")
HTTP_PORT = int(os.environ.get("ELDER_WEB_PORT", "8080"))
USB_AT_PORT = "usb:2c7c:0901"


class DeviceBridge:
    def __init__(self, mcu_port: str, at_port: str):
        self.mcu_port = mcu_port
        self.at_port = at_port
        self.lock = threading.Lock()
        self.at_lock = threading.Lock()
        self.mcu_ser = None
        self.running = True
        self.in_maintenance = False
        self.logs = deque(maxlen=250)
        self.history = deque(maxlen=60)
        self.state = {
            "mcu_connected": False,
            "mcu_port": mcu_port,
            "at_port": at_port,
            "registered": False,
            "storage_ok": False,
            "mic_ready": False,
            "boot_clean": 0,
            "phone1_set": False,
            "clock_synced": False,
            "device_utc": 0,
            "device_time_str": "--",
            "tap_ok": False,
            "aht_ok": False,
            "temp_c": None,
            "humidity": None,
            "csq": None,
            "carrier": "--",
            "volte": False,
            "last_seen": None,
            "mode": "NORMAL",
            "ringing": False,
            "stranger_ringing": False,
            "stranger_num": "",
            "in_call": False,
        }
        self._last_diag = 0.0
        self._last_call_diag = float("-inf")
        self._last_at = 0.0
        self._last_hist = 0.0
        threading.Thread(target=self._mcu_loop, daemon=True).start()
        threading.Thread(target=self._at_poll_loop, daemon=True).start()

    def _add_log(self, source: str, text: str):
        ts = datetime.now(TZ_CN).strftime("%H:%M:%S")
        self.logs.append({"ts": ts, "src": source, "msg": text})

    def _parse_mcu_line(self, line: str):
        now_iso = datetime.now(TZ_CN).strftime("%H:%M:%S")
        self.state["last_seen"] = now_iso

        m_hb = re.search(r"HEARTBEAT\s+([01])([01])([01])([01])([01])", line)
        if m_hb:
            self.state["registered"] = m_hb.group(1) == "1"
            self.state["storage_ok"] = m_hb.group(2) == "1"
            self.state["mic_ready"] = m_hb.group(4) == "1"
            self.state["mode"] = "NORMAL"

        if "REGISTERED" in line and "NO_SERVICE" not in line:
            self.state["registered"] = True
        elif "NO_SERVICE" in line:
            self.state["registered"] = False
        elif "MAINTENANCE" in line:
            self.state["mode"] = "MAINTENANCE"
        elif "BOOT" in line:
            self.state["mode"] = "NORMAL"
            self.state["ringing"] = False
            self.state["stranger_ringing"] = False
            self.state["stranger_num"] = ""
            self.state["in_call"] = False
        elif "INCOMING_RING" in line:
            self.state["ringing"] = True
            self.state["stranger_ringing"] = False
        elif "STRANGER_RING" in line:
            self.state["ringing"] = True
            self.state["stranger_ringing"] = True
        elif "STRANGER_CALL" in line:
            m_sc = re.search(r"STRANGER_CALL\s+(\S+)", line)
            self.state["stranger_num"] = m_sc.group(1) if m_sc else ""
            self.state["stranger_ringing"] = True
            self.state["ringing"] = True
        elif "CALL_END" in line:
            self.state["ringing"] = False
            self.state["stranger_ringing"] = False
            self.state["stranger_num"] = ""
            self.state["in_call"] = False

        m_diag = re.search(
            r"DIAG\s+btn=(\d+)\s+bc=(\d+)\s+reg=(\d+)\s+ph1=(\d+)\s+utc=(\d+)\s+clk=(\d+)\s+tap=(\d+)\s+aht=(\d+)\s+t10=(-?\d+)\s+hum=(\d+)(?:\s+ring=(\d+)\s+call=(\d+))?",
            line,
        )
        if m_diag:
            self.state["boot_clean"] = int(m_diag.group(2))
            self.state["registered"] = m_diag.group(3) == "1"
            self.state["phone1_set"] = m_diag.group(4) == "1"
            utc = int(m_diag.group(5))
            self.state["device_utc"] = utc
            if utc > 1700000000:
                dt = datetime.fromtimestamp(utc, TZ_CN)
                self.state["device_time_str"] = dt.strftime("%Y-%m-%d %H:%M:%S")
            self.state["clock_synced"] = m_diag.group(6) == "1"
            self.state["tap_ok"] = m_diag.group(7) == "1"
            aht_ok = m_diag.group(8) == "1"
            self.state["aht_ok"] = aht_ok
            if m_diag.group(11) is not None:
                self._last_call_diag = time.monotonic()
                self.state["ringing"] = m_diag.group(11) == "1"
                self.state["in_call"] = m_diag.group(12) == "1"
            if aht_ok:
                temp_c = round(int(m_diag.group(9)) / 10.0, 1)
                hum = int(m_diag.group(10))
                self.state["temp_c"] = temp_c
                self.state["humidity"] = hum
                if time.time() - self._last_hist >= 10:
                    self._last_hist = time.time()
                    self.history.append({"ts": now_iso, "temp": temp_c, "hum": hum})
            # Don't spam logs with routine DIAG lines
            return

        self._add_log("MCU", line)

    def _mcu_loop(self):
        buf = b""
        while self.running:
            if self.in_maintenance:
                time.sleep(0.1)
                continue
            try:
                if self.mcu_ser is None or not self.mcu_ser.is_open:
                    self.mcu_ser = serial.Serial(self.mcu_port, 115200, timeout=0.2)
                    self.state["mcu_connected"] = True
                    self.state["mcu_port"] = self.mcu_port
                    self._add_log("SYS", f"已连接白板串口 {self.mcu_port}")
                    time.sleep(0.2)
                    self.mcu_ser.write(b"diag\n")
                    self._last_diag = time.time()

                chunk = self.mcu_ser.read(256)
                if chunk:
                    buf += chunk
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        text = raw.decode("utf-8", errors="replace").strip()
                        if text:
                            with self.lock:
                                self._parse_mcu_line(text)

                if time.time() - self._last_diag >= 1.8 and not self.in_maintenance:
                    self._last_diag = time.time()
                    self.mcu_ser.write(b"diag\n")
            except Exception as exc:
                self.state["mcu_connected"] = False
                if self.mcu_ser is not None:
                    try:
                        self.mcu_ser.close()
                    except Exception:
                        pass
                    self.mcu_ser = None
                self._add_log("ERR", f"白板串口断开: {exc}")
                time.sleep(2.0)

    def _at_command(self, cmd: str, wait: float = 0.35) -> str:
        with self.at_lock:
            if self.at_port == USB_AT_PORT:
                try:
                    from quectel_usb_at import transact
                    return transact(cmd).decode("utf-8", errors="replace")
                except (OSError, ValueError) as exc:
                    return f"USB AT：{exc}"
            try:
                with serial.Serial(self.at_port, 115200, timeout=0.5) as at:
                    at.reset_input_buffer()
                    at.write((cmd + "\r\n").encode("ascii"))
                    time.sleep(wait)
                    return at.read(at.in_waiting or 512).decode("utf-8", errors="replace")
            except Exception:
                return ""

    def _at_poll_loop(self):
        while self.running:
            if time.time() - self._last_at >= 15.0:
                self._last_at = time.time()
                csq_raw = self._at_command("AT+CSQ", 0.25)
                m = re.search(r"\+CSQ:\s*(\d+),", csq_raw)
                if m:
                    val = int(m.group(1))
                    self.state["csq"] = None if val == 99 else val

                nw_raw = self._at_command("AT+QNWINFO", 0.25)
                m_nw = re.search(r'\+QNWINFO:\s*"([^"]+)","([^"]+)","([^"]+)"', nw_raw)
                if m_nw:
                    plmn = m_nw.group(2)
                    op_map = {"46000": "中国移动", "46002": "中国移动", "46007": "中国移动",
                              "46001": "中国联通", "46006": "中国联通", "46009": "中国联通",
                              "46011": "中国电信", "46003": "中国电信", "46005": "中国电信"}
                    op = op_map.get(plmn, plmn)
                    self.state["carrier"] = f"{op} · {m_nw.group(1)}"

                ims_raw = self._at_command("AT+CIREG?", 0.25)
                self.state["volte"] = "+CIREG: 0,1" in ims_raw or "+CIREG: 1,1" in ims_raw
            time.sleep(1.0)

    def press_button(self):
        if self.mcu_ser and self.mcu_ser.is_open:
            self.mcu_ser.write(b"btn\n")
            self._add_log("WEB", "已触发模拟按键（拨号/接听/挂断）")
            return True, "已发送按键指令"
        return False, "白板串口未连接"

    def play_tts(self, text: str):
        text = text.strip()
        if not text:
            return False, "播报内容不能为空"
        if len(text) > 60:
            return False, "单次播报请控制在 60 字以内"
        if self.at_port == USB_AT_PORT:
            if (not self.state["mcu_connected"] or self.in_maintenance
                    or time.monotonic() - self._last_call_diag > 5):
                return False, "未获取白板实时状态，请等设备连接后再试"
            if self.state["ringing"] or self.state["stranger_ringing"] or self.state["in_call"]:
                return False, "来电或通话中，请在空闲时测试播报"
        try:
            hex_str = text.encode("utf-16-be").hex().upper()
        except UnicodeEncodeError:
            return False, "播报内容包含无法编码的字符"
        resp = self._at_command(f'AT+QTTS=1,"{hex_str}"', 0.6)
        if "OK" in resp.splitlines():
            self._add_log("WEB", f"已触发语音播报（{len(text)}字）")
            return True, "已开始播报"
        return False, f"播报失败：{resp.strip() or 'AT口未响应'}"

    def _run_maintenance(self, commands):
        self.in_maintenance = True
        time.sleep(0.25)
        results = []
        try:
            if self.mcu_ser is None or not self.mcu_ser.is_open:
                self.mcu_ser = serial.Serial(self.mcu_port, 115200, timeout=0.5)
            self.mcu_ser.reset_input_buffer()
            self.mcu_ser.write(b"maintain\n")
            time.sleep(0.45)
            _ = self.mcu_ser.read(self.mcu_ser.in_waiting or 256)

            for cmd, wait_s in commands:
                self.mcu_ser.write((cmd + "\n").encode("ascii"))
                time.sleep(wait_s)
                reply = self.mcu_ser.read(self.mcu_ser.in_waiting or 512).decode("utf-8", errors="replace").strip()
                results.append(reply)
            return True, results
        except Exception as exc:
            return False, [str(exc)]
        finally:
            self.in_maintenance = False
            self._last_diag = 0.0

    def sync_clock(self):
        now_str = datetime.now(TZ_CN).strftime("%Y-%m-%d %H:%M:%S")
        ok, res = self._run_maintenance([
            (f"clock {now_str}", 0.4),
            ("reboot", 0.4),
        ])
        if ok and any("OK" in r for r in res):
            self._add_log("WEB", f"已同步北京时间 {now_str} 并重启")
            return True, f"已同步时间 {now_str}，设备正在重启"
        return False, "校时失败，请检查串口连接"

    def set_phone(self, slot: int, number: str):
        if slot not in (1, 2, 3):
            return False, "联系人槽位须为 1–3"
        number = number.strip()
        if number != "-" and not re.match(r"^(\+?\d{7,15})$", number):
            return False, "号码格式不正确（请输入11位手机号或 '-' 清除）"
        now_str = datetime.now(TZ_CN).strftime("%Y-%m-%d %H:%M:%S")
        ok, res = self._run_maintenance([
            (f"clock {now_str}", 0.4),
            (f"phone {slot} {number}", 2.2),
            ("reboot", 0.4),
        ])
        if ok and len(res) >= 2 and "OK" in res[1]:
            action = "清除" if number == "-" else "更新"
            self._add_log("WEB", f"已{action}联系人 {slot} 号位并写入内部 Flash，设备重启中")
            return True, f"联系人 {slot} 号位已{action}并保存，设备正在重启"
        return False, "保存联系人失败（请确认号码不重复且格式正确）"

    def reboot_device(self):
        ok, _ = self._run_maintenance([("reboot", 0.4)])
        if ok:
            self._add_log("WEB", "已发送软重启指令")
            return True, "设备正在重启"
        return False, "重启指令发送失败"

    def reconnect(self, mcu_port: str, at_port: str):
        self.in_maintenance = True
        time.sleep(0.2)
        if self.mcu_ser is not None:
            try:
                self.mcu_ser.close()
            except Exception:
                pass
            self.mcu_ser = None
        self._last_call_diag = float("-inf")
        self.mcu_port = mcu_port
        self.at_port = at_port
        self.state["mcu_port"] = mcu_port
        self.state["at_port"] = at_port
        self.in_maintenance = False
        self._last_at = 0.0
        self._add_log("SYS", f"已切换串口：白板={mcu_port}，黑板AT={at_port}")
        return True, "串口配置已更新"


bridge = DeviceBridge(DEFAULT_MCU_PORT, DEFAULT_AT_PORT)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        return

    def _json(self, code: int, payload: dict):
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _read_json(self) -> dict:
        length = int(self.headers.get("Content-Length", "0"))
        if length <= 0 or length > 8192:
            return {}
        try:
            return json.loads(self.rfile.read(length).decode("utf-8"))
        except Exception:
            return {}

    def do_GET(self):
        if self.path == "/" or self.path.startswith("/?"):
            html_path = os.path.join(BASE_DIR, "index.html")
            with open(html_path, "rb") as f:
                data = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return

        if self.path == "/api/state":
            with bridge.lock:
                payload = {
                    "state": dict(bridge.state),
                    "logs": list(bridge.logs)[-80:],
                    "history": list(bridge.history),
                }
            self._json(200, payload)
            return

        if self.path == "/api/ports":
            ports = [{"device": p.device, "desc": p.description} for p in serial.tools.list_ports.comports()]
            self._json(200, {"ports": ports})
            return

        self._json(404, {"ok": False, "message": "Not Found"})

    def do_POST(self):
        data = self._read_json()
        if self.path == "/api/action/button":
            ok, msg = bridge.press_button()
            self._json(200 if ok else 400, {"ok": ok, "message": msg})
        elif self.path == "/api/action/tts":
            ok, msg = bridge.play_tts(str(data.get("text", "")))
            self._json(200 if ok else 400, {"ok": ok, "message": msg})
        elif self.path == "/api/action/clock":
            ok, msg = bridge.sync_clock()
            self._json(200 if ok else 400, {"ok": ok, "message": msg})
        elif self.path == "/api/action/reboot":
            ok, msg = bridge.reboot_device()
            self._json(200 if ok else 400, {"ok": ok, "message": msg})
        elif self.path == "/api/config/phone":
            try:
                slot = int(data.get("slot", 1))
            except Exception:
                slot = 0
            ok, msg = bridge.set_phone(slot, str(data.get("number", "")))
            self._json(200 if ok else 400, {"ok": ok, "message": msg})
        elif self.path == "/api/connect":
            ok, msg = bridge.reconnect(
                str(data.get("mcu_port", DEFAULT_MCU_PORT)),
                str(data.get("at_port", DEFAULT_AT_PORT)),
            )
            self._json(200, {"ok": ok, "message": msg})
        elif self.path == "/api/logs/clear":
            bridge.logs.clear()
            self._json(200, {"ok": True, "message": "日志已清空"})
        else:
            self._json(404, {"ok": False, "message": "Unknown endpoint"})


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", HTTP_PORT), Handler)
    print(f"Elder-Box Web Console listening on http://127.0.0.1:{HTTP_PORT} (MCU={DEFAULT_MCU_PORT}, AT={DEFAULT_AT_PORT})", flush=True)
    server.serve_forever()
