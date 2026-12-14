#!/usr/bin/env python3
"""Protocol-aware serial GUI host tool for CiosZhong ePSU."""

from __future__ import annotations

import queue
import re
import sys
import threading
import tkinter as tk
from tkinter import messagebox, ttk
from typing import Optional

import serial
from serial.tools import list_ports


PREFERRED_KEYWORDS = ["USB", "CH340", "CP210", "FTDI", "UART", "CDC", "ACM"]
PROTO_PREFIXES = (
    "OK",
    "ERR",
    "SENSOR ",
    "dout=",
    "dac=",
    "pwm0=",
    "state=",
    "temp1=",
    "pdc0=",
    "ac=",
    "din=",
    "commands:",
)
FIRMWARE_LOG_PREFIX_REGEX = re.compile(r"^\s*(?:S1|S2|SOLO)\s*[:：]", re.IGNORECASE)

DOUT_PINS = [
    (0, "PH1", "trolley_enable_drv"),
    (1, "PH9", "wdi"),
    (2, "PA12", "pg_13v5"),
    (3, "PB6", "k13_en"),
    (4, "PC8", "dbg_led0"),
    (5, "PC9", "dbg_led1"),
    (6, "PC10", "dbg_led2"),
    (7, "PD0", "led_pwr_24_on"),
    (8, "PD1", "led_cp_224v_on"),
    (9, "PD2", "led_grid_pwr_in"),
    (10, "PD3", "led_ups_in"),
    (11, "PD4", "led_system_on"),
    (12, "PD5", "led_s2_solo_sys"),
    (13, "PD6", "led_trolley_connected"),
    (14, "PD7", "led_is_pc_on"),
    (15, "PD10", "led_s2_sys_on"),
    (16, "PD12", "led_app_host_on"),
    (17, "PI4", "k5_drv"),
    (18, "PI5", "k6_drv"),
    (19, "PI6", "k3_drv"),
    (20, "PI7", "k2_drv"),
    (21, "PI8", "k4_drv"),
    (22, "PI9", "k7_drv"),
    (23, "PI10", "k10_en"),
    (24, "PI11", "k11_en"),
    (25, "PI12", "k12_en"),
    (26, "PI13", "k8_1_en"),
    (27, "PI14", "k8_2_en"),
    (28, "PI15", "k9_en"),
    (29, "PJ11", "drv_is_pc_site_on"),
    (30, "PJ12", "drv_app_host_site_on"),
    (31, "PJ13", "mains_connected_is_pc"),
    (32, "PJ14", "mains_connected_mcu"),
]

ADC_CHANNELS = [
    (0, "PH2", "adc_12v", "ADC3_INP13", ("adc_12v", "12V")),
    (1, "PF11", "adc_pdc7", "ADC1_INP2", ("adc_pdc7", "pdc7")),
    (2, "PF12", "adc_pdc6", "ADC1_INP6", ("adc_pdc6", "pdc6")),
    (3, "PF13", "adc_pdc5", "ADC2_INP2", ("adc_pdc5", "pdc5")),
    (4, "PF14", "adc_5v0", "ADC2_INP6", ("adc_5v0", "5V", "5v0")),
    (5, "PA3", "adc_temp1", "ADC12_INP15", ("adc_temp1", "temp1")),
    (6, "PA4", "adc_temp2", "ADC12_INP18", ("adc_temp2", "temp2")),
    (7, "PA6", "adc_pdc0", "ADC12_INP3", ("adc_pdc0", "pdc0", "adc_pa6", "pa6")),
    (8, "PA0_C", "adc_pdc4", "ADC12_INP0", ("adc_pdc4", "pdc4")),
    (9, "PB0", "adc_pdc2", "ADC12_INP9", ("adc_pdc2", "pdc2")),
    (10, "PB1", "adc_pdc3", "ADC12_INP5", ("adc_pdc3", "pdc3")),
    (11, "PC0", "adc_3v3", "ADC3_INP10", ("adc_3v3", "3V3")),
    (12, "PC2", "adc_pdc1", "ADC3_INP12", ("adc_pdc1", "pdc1")),
    (13, "PC2_C", "adc_vin", "ADC3_INP0", ("adc_vin", "vin")),
    (14, "PC3_C", "adc_pdc0_alt", "ADC3_INP1", ("adc_pdc0_alt", "pdc0_alt")),
]

ADC_ALIAS_TO_INDEXES: dict[str, list[int]] = {}
for channel_idx, _gpio, _label, _source, aliases in ADC_CHANNELS:
    for alias in aliases:
        ADC_ALIAS_TO_INDEXES.setdefault(alias.lower(), []).append(channel_idx)

PROTOCOL_KEYWORDS = {
    "ok",
    "err",
    "dout",
    "dac",
    "wv",
    "pwm0",
    "pwm1",
    "state",
    "faults",
    "temp1",
    "temp2",
    "pdc0",
    "12v",
    "5v",
    "3v3",
    "ac",
    "din",
    "commands",
    "sensor",
    *ADC_ALIAS_TO_INDEXES.keys(),
}

CONTROL_OUTPUTS = {idx for idx, _gpio, _name in DOUT_PINS if idx != 1}

DIN_PINS = [
    (0, "PH5", "grid_main_relay_status"),
    (1, "PH6", "me_box_error"),
    (2, "PA8", "fault0"),
    (3, "PA9", "fault1"),
    (4, "PA10", "fault2"),
    (5, "PA11", "fault3"),
    (6, "PB12", "temp_alert"),
    (7, "PC6", "led_pwr_24_fb"),
    (8, "PC11", "fault4"),
    (9, "PC12", "fault5"),
    (10, "PC13", "fault6"),
    (11, "PD13", "trl_mu_connected_mcu"),
    (12, "PD14", "trl_mu_connected_is_pc"),
    # 13-15: PJ0/PJ1/PJ2 were restored from former LED outputs (DOUT 33-35)
    # to status inputs in the updated hardware revision. In the latest
    # app.overlay din_config they occupy reg 13/14/15.
    (13, "PJ0", "system_on_off"),
    (14, "PJ1", "system_reset"),
    (15, "PJ2", "s1_system_config"),

    # 16-23: 其余系统控制输入顺延 +3
    (16, "PJ3", "s2_system_config"),
    (17, "PJ4", "solo_system_config"),
    (18, "PJ5", "trolley_connected"),
    (19, "PJ7", "app_host_on"),
    (20, "PJ8", "smart_whs_indicate"),
    (21, "PJ9", "drawer_indicate"),
    (22, "PJ10", "smart_ctrl_whs_search"),
    (23, "PJ15", "is_pc_on"),
]

DOUT_REGEX = re.compile(r"^dout=0x([0-9A-Fa-f]+)$")
# ---- 固件日志解析：只关心 DIN / DOUT 的变化明细 ----
#   S1 DIN: 0x00CCC77F (+IS_PC_ALIVE -TROLLEY_CONN)
DIN_EDGE_REGEX = re.compile(r"(?P<sys>S[12])\s+DIN:\s*0x[0-9A-Fa-f]+\s*\((?P<chg>[^)]*)\)")
#   S1 RUN (T2) out: r=0x.. l=0x.. d=0x.. ind=BLINK_2Hz
OUT_STATE_REGEX = re.compile(
    r"(?P<sys>S[12])\s+(?P<state>.+?)\s+out:\s+"
    r"r=0x(?P<r>[0-9A-Fa-f]+)\s+l=0x(?P<l>[0-9A-Fa-f]+)\s+"
    r"d=0x(?P<d>[0-9A-Fa-f]+)\s+ind=(?P<ind>\S+)")

DIN_NAME_BY_BIT = {bit: name for bit, _pin, name in DIN_PINS}
DIN_SNAPSHOT_REGEX = re.compile(r"din=0x([0-9A-Fa-f]+)")
STATE_LINE_REGEX = re.compile(r"S[12]:\s*->\s*\S.*$")
#   SM ind=ON (was BLINK_2Hz)
IND_MODE_REGEX = re.compile(r"SM ind=(?P<cur>\S+)\s*\(was\s+(?P<prev>\S+)\)")

# 与状态机相关的输入信号（固件 DIN 日志里的名字）
# 不显示的调试/看门狗信号
HIDDEN_DOUT = {"wdi", "dbg_led0", "dbg_led1", "dbg_led2"}

def _group_of(name: str) -> str:
    """按名字判断该位属于哪个输出组，避免 REL 里列出 LED/DRV 的位。"""
    if name.startswith("led_"):
        return "LED"
    if name.startswith("drv_") or name.startswith("mains_connected_"):
        return "DRV"
    if name.endswith("_en") or name.endswith("_drv"):
        return "REL"
    return "?"

SM_RELEVANT_DIN = {
    "IS_PC_ALIVE", "APP_HOST_ALIVE", "TROLLEY_CONN", "SYSTEM_RESET",
    "S1_CFG", "S2_CFG", "SOLO_CFG", "mains_ok", "grid_main_relay",
}
DOUT_NAME_BY_BIT = {bit: name for bit, _pin, name in DOUT_PINS}


def _changed_names(prev: int, cur: int, table: dict, want: str = "?") -> str:
    out = []
    for bit in range(64):
        m = 1 << bit
        if (prev ^ cur) & m:
            name = table.get(bit, "bit%d" % bit)
            if name in HIDDEN_DOUT or _group_of(name) != want:
                continue
            out.append(("+" if cur & m else "-") + name)
    return " ".join(out)

DIN_REGEX = re.compile(r"^din=0x([0-9A-Fa-f]+)$")
KEY_VALUE_REGEX = re.compile(r"([A-Za-z0-9_]+)=([^\s]+)")
SENSOR_REGEX = re.compile(r"SENSOR\s+(\w+)\s*:\s*(.+?)\s*$")
AIN_REGEX = re.compile(r"AIN\[\s*\d+\]\s+([A-Za-z0-9_]+)\s+(.+?)\s+raw=\s*\d+.*$", re.IGNORECASE)

# 固件每个状态的全量输出行：
#   S1 RUN (T2) out: r=0x... l=0x... d=0x... ind=BLINK_2Hz
OUT_REGEX = re.compile(
    # 注意：append_rx() 收到的行可能带 "[LOG] " / "[RX] " 前缀，所以不加 ^ 锚点
    r"(?P<sys>S1|S2)\s+(?P<state>.+?)\s+out:\s+"
    r"r=0x(?P<r>[0-9A-Fa-f]+)\s+l=0x(?P<l>[0-9A-Fa-f]+)\s+"
    r"d=0x(?P<d>[0-9A-Fa-f]+)\s+ind=(?P<ind>\S+)\s*$"
)


def score_port(port: list_ports.ListPortInfo) -> int:
    text = f"{port.device} {port.description} {port.manufacturer} {port.hwid}".upper()
    return sum(1 for keyword in PREFERRED_KEYWORDS if keyword in text)


def sorted_ports() -> list[list_ports.ListPortInfo]:
    ports = list(list_ports.comports())
    ports.sort(key=score_port, reverse=True)
    return ports


class SerialGuiApp:
    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.root.title("Serial Host Tool")
        self.root.geometry("1320x780")

        self.ser: Optional[serial.Serial] = None
        self.stop_event = threading.Event()
        self.rx_queue: queue.Queue[str] = queue.Queue()
        self.reader_thread: Optional[threading.Thread] = None
        self.auto_timer_id: Optional[str] = None
        self.poll_timer_id: Optional[str] = None
        self.log_max_lines = 3000
        self.din_query_enabled = True
        self.pending_din_probe = False

        self.port_var = tk.StringVar(value="")
        self.baud_var = tk.StringVar(value="115200")
        self.auto_detect_var = tk.BooleanVar(value=True)
        # Show firmware printk/log lines by default; users can enable the
        # protocol-only filter when they want a quieter communication view.
        self.only_proto_var = tk.BooleanVar(value=False)
        self.status_var = tk.StringVar(value="Disconnected")

        self.info_state_var = tk.StringVar(value="state=n/a")
        self.info_temp_var = tk.StringVar(value="temp=n/a")
        self.info_power_var = tk.StringVar(value="power=n/a")
        self.info_ac_var = tk.StringVar(value="ac=n/a")

        self.doutall_var = tk.StringVar(value="0x0")
        self.dac_mv_var = tk.StringVar(value="1500")
        self.dacwv_var = tk.StringVar(value="0")
        self.pwm_ch_var = tk.StringVar(value="0")
        self.pwm_freq_var = tk.StringVar(value="50")
        self.pwm_duty_var = tk.StringVar(value="50")
        self.pwmoff_ch_var = tk.StringVar(value="0")

        self.dout_vars: dict[int, tk.IntVar] = {}
        self.dout_lamps: dict[int, tuple[tk.Canvas, int]] = {}
        self.din_lamps: dict[int, tuple[tk.Canvas, int]] = {}
        self.adc_value_vars: dict[int, tk.StringVar] = {}

        self._build_ui()
        self.refresh_ports(auto_select=True)
        self._schedule_ui_queue_poll()
        self._schedule_auto_connect()
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

    def _build_ui(self) -> None:
        top = ttk.Frame(self.root, padding=10)
        top.pack(fill=tk.X)

        ttk.Label(top, text="Port:").grid(row=0, column=0, sticky=tk.W, padx=(0, 6))
        self.port_combo = ttk.Combobox(top, textvariable=self.port_var, width=24, state="readonly")
        self.port_combo.grid(row=0, column=1, sticky=tk.W)

        ttk.Button(top, text="Refresh", command=lambda: self.refresh_ports(auto_select=False)).grid(
            row=0, column=2, padx=8
        )

        ttk.Label(top, text="Baud:").grid(row=0, column=3, sticky=tk.W, padx=(8, 6))
        self.baud_entry = ttk.Entry(top, textvariable=self.baud_var, width=10)
        self.baud_entry.grid(row=0, column=4, sticky=tk.W)

        self.connect_btn = ttk.Button(top, text="Connect", command=self.connect)
        self.connect_btn.grid(row=0, column=5, padx=8)

        self.disconnect_btn = ttk.Button(top, text="Disconnect", command=self.disconnect, state=tk.DISABLED)
        self.disconnect_btn.grid(row=0, column=6)

        ttk.Checkbutton(top, text="Auto-detect and connect", variable=self.auto_detect_var).grid(
            row=0, column=7, padx=(12, 0), sticky=tk.W
        )

        status_bar = ttk.Frame(self.root, padding=(10, 0, 10, 8))
        status_bar.pack(fill=tk.X)
        ttk.Label(status_bar, text="Status:").pack(side=tk.LEFT)
        ttk.Label(status_bar, textvariable=self.status_var).pack(side=tk.LEFT, padx=(5, 0))
        ttk.Checkbutton(status_bar, text="Show protocol lines only", variable=self.only_proto_var).pack(side=tk.RIGHT)

        summary = ttk.Frame(self.root, padding=(10, 0, 10, 8))
        summary.pack(fill=tk.X)
        ttk.Label(summary, textvariable=self.info_state_var, width=34).pack(side=tk.LEFT)
        ttk.Label(summary, textvariable=self.info_temp_var, width=24).pack(side=tk.LEFT)
        ttk.Label(summary, textvariable=self.info_power_var, width=40).pack(side=tk.LEFT)
        ttk.Label(summary, textvariable=self.info_ac_var, width=20).pack(side=tk.LEFT)

        body = ttk.Panedwindow(self.root, orient=tk.HORIZONTAL)
        body.pack(fill=tk.BOTH, expand=True, padx=8, pady=(0, 8))

        left_frame = ttk.Frame(body)
        right_frame = ttk.Frame(body)
        body.add(left_frame, weight=3)
        body.add(right_frame, weight=2)

        cmd_frame = ttk.Labelframe(left_frame, text="Command Control")
        cmd_frame.pack(fill=tk.X)

        dout_panel = ttk.Labelframe(right_frame, text="DOUT Control")
        dout_panel.pack(fill=tk.BOTH, expand=True)
        adc_panel = ttk.Labelframe(right_frame, text="ADC Channels")
        adc_panel.pack(fill=tk.BOTH, expand=True, pady=(6, 0))
        din_panel = ttk.Labelframe(right_frame, text="DIN Status")
        din_panel.pack(fill=tk.BOTH, expand=False, pady=(6, 0))

        cmd_top = ttk.Frame(cmd_frame)
        cmd_top.pack(fill=tk.X, padx=6, pady=(6, 2))
        for label, cmd in [("help", "help"), ("info", "info"), ("ain raw", "ain raw"), ("dout", "getdout"), ("dac", "getdac"), ("pwm", "getpwm")]:
            ttk.Button(cmd_top, text=label, width=7, command=lambda c=cmd: self.send_protocol_line(c)).pack(side=tk.LEFT, padx=(0, 4))
        ttk.Button(cmd_top, text="din", width=7, command=self.query_din_manual).pack(side=tk.LEFT, padx=(0, 4))

        form = ttk.Frame(cmd_frame)
        form.pack(fill=tk.X, padx=6, pady=(4, 6))

        ttk.Label(form, text="doutall").grid(row=0, column=0, sticky=tk.W)
        ttk.Entry(form, width=14, textvariable=self.doutall_var).grid(row=0, column=1, padx=(3, 6))
        ttk.Button(form, text="Send", width=5, command=self.send_doutall).grid(row=0, column=2, sticky=tk.W)
        ttk.Button(form, text="Refresh", width=6, command=lambda: self.send_protocol_line("getdout")).grid(row=0, column=3, padx=(6, 0), sticky=tk.W)

        ttk.Label(form, text="dac").grid(row=1, column=0, sticky=tk.W, pady=(6, 0))
        ttk.Entry(form, width=8, textvariable=self.dac_mv_var).grid(row=1, column=1, padx=(3, 6), pady=(6, 0))
        ttk.Button(form, text="Send", width=5, command=self.send_dac).grid(row=1, column=2, pady=(6, 0), sticky=tk.W)

        ttk.Label(form, text="dacwv").grid(row=1, column=3, sticky=tk.W, pady=(6, 0), padx=(8, 0))
        ttk.Entry(form, width=4, textvariable=self.dacwv_var).grid(row=1, column=4, padx=(3, 6), pady=(6, 0))
        ttk.Button(form, text="Send", width=5, command=self.send_dacwv).grid(row=1, column=5, pady=(6, 0), sticky=tk.W)

        pwm_row = ttk.Frame(form)
        pwm_row.grid(row=2, column=0, columnspan=7, sticky=tk.W, pady=(6, 0))

        ttk.Label(pwm_row, text="ch").pack(side=tk.LEFT)
        ttk.Entry(pwm_row, width=4, textvariable=self.pwm_ch_var).pack(side=tk.LEFT, padx=(3, 8))
        ttk.Label(pwm_row, text="Hz").pack(side=tk.LEFT)
        ttk.Entry(pwm_row, width=6, textvariable=self.pwm_freq_var).pack(side=tk.LEFT, padx=(3, 8))
        ttk.Label(pwm_row, text="%").pack(side=tk.LEFT)
        ttk.Entry(pwm_row, width=6, textvariable=self.pwm_duty_var).pack(side=tk.LEFT, padx=(3, 8))
        ttk.Button(pwm_row, text="Send PWM", width=8, command=self.send_pwm).pack(side=tk.LEFT)

        off_row = ttk.Frame(form)
        off_row.grid(row=3, column=0, columnspan=7, sticky=tk.W, pady=(6, 0))
        ttk.Label(off_row, text="off ch").pack(side=tk.LEFT)
        ttk.Entry(off_row, width=4, textvariable=self.pwmoff_ch_var).pack(side=tk.LEFT, padx=(3, 8))
        ttk.Button(off_row, text="Stop", width=5, command=self.send_pwmoff).pack(side=tk.LEFT)

        log_frame = ttk.Labelframe(left_frame, text="Communication Log")
        log_frame.pack(fill=tk.BOTH, expand=True, pady=(6, 0))
        self._build_log_panel(log_frame)

        self._build_dout_panel(dout_panel)
        self._build_adc_panel(adc_panel)
        self._build_din_panel(din_panel)

    def _build_log_panel(self, panel: ttk.Labelframe) -> None:
        header = ttk.Frame(panel)
        header.pack(fill=tk.X, padx=6, pady=(6, 2))
        ttk.Label(header, text="RX/TX Log").pack(side=tk.LEFT)
        ttk.Button(header, text="Clear", width=6, command=self.clear_log).pack(side=tk.RIGHT)

        body = ttk.Frame(panel)
        body.pack(fill=tk.BOTH, expand=True, padx=6, pady=(0, 6))

        self.log_text = tk.Text(
            body,
            wrap=tk.CHAR,
            state=tk.DISABLED,
            font=("Consolas", 9),
            height=12,
            borderwidth=1,
            relief="solid",
            background="#f8fafc",
        )
        log_scroll = ttk.Scrollbar(body, orient=tk.VERTICAL, command=self.log_text.yview)
        self.log_text.configure(yscrollcommand=log_scroll.set)
        log_scroll.pack(side=tk.RIGHT, fill=tk.Y)
        self.log_text.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        self.log_text.tag_configure("tx", foreground="#166534")
        self.log_text.tag_configure("rx", foreground="#1d4ed8")
        self.log_text.tag_configure("sys", foreground="#7c3aed")
        self.log_text.tag_configure("err", foreground="#dc2626")
        self.log_text.tag_configure("log", foreground="#64748b")
        self.log_text.tag_configure("out", foreground="#b45309")
        self.log_text.tag_configure("outdetail", foreground="#a16207")
        self.log_text.tag_configure("state", foreground="#1d4ed8")

    def _build_dout_panel(self, panel: ttk.Labelframe) -> None:
        canvas = tk.Canvas(panel, borderwidth=0, highlightthickness=0)
        scroll = ttk.Scrollbar(panel, orient=tk.VERTICAL, command=canvas.yview)
        canvas.configure(yscrollcommand=scroll.set)

        holder = ttk.Frame(canvas)
        holder_window = canvas.create_window((0, 0), window=holder, anchor="nw")
        holder.bind(
            "<Configure>",
            lambda _e: canvas.configure(scrollregion=canvas.bbox("all")),
        )
        canvas.bind(
            "<Configure>",
            lambda e: canvas.itemconfigure(holder_window, width=e.width),
        )

        headers = ttk.Frame(holder)
        headers.grid(row=0, column=0, sticky=tk.EW, padx=6, pady=(6, 4))
        ttk.Label(headers, text="IDX", width=4).grid(row=0, column=0, sticky=tk.W)
        ttk.Label(headers, text="GPIO", width=6).grid(row=0, column=1, sticky=tk.W)
        ttk.Label(headers, text="Signal", width=24).grid(row=0, column=2, sticky=tk.W)
        ttk.Label(headers, text="Ctl", width=6).grid(row=0, column=3, sticky=tk.W)
        ttk.Label(headers, text="LED", width=4).grid(row=0, column=4, sticky=tk.W)

        ordered_dout_pins = sorted(DOUT_PINS, key=lambda item: item[0])
        for row, (idx, gpio, name) in enumerate(ordered_dout_pins, start=1):
            line = ttk.Frame(holder, borderwidth=1, relief="groove")
            line.grid(row=row, column=0, sticky=tk.EW, padx=6, pady=1)
            line.columnconfigure(2, weight=1)

            ttk.Label(line, text=f"{idx:02d}", width=4).grid(row=0, column=0, sticky=tk.W, padx=(4, 2), pady=3)
            ttk.Label(line, text=gpio, width=6).grid(row=0, column=1, sticky=tk.W, pady=3)
            ttk.Label(line, text=name, anchor="w").grid(row=0, column=2, sticky=tk.EW, padx=(0, 6), pady=3)

            var = tk.IntVar(value=0)
            self.dout_vars[idx] = var
            if idx in CONTROL_OUTPUTS:
                ttk.Checkbutton(
                    line,
                    text="",
                    variable=var,
                    command=lambda i=idx: self._on_dout_toggle(i),
                ).grid(row=0, column=3, sticky=tk.W, pady=3)
            else:
                ttk.Label(line, text="-", width=4).grid(row=0, column=3, sticky=tk.W, pady=3)

            lamp_canvas = tk.Canvas(line, width=18, height=18, highlightthickness=0)
            lamp = lamp_canvas.create_oval(2, 2, 16, 16, fill="#6b7280", outline="#374151")
            lamp_canvas.grid(row=0, column=4, sticky=tk.W, padx=(2, 6), pady=3)
            self.dout_lamps[idx] = (lamp_canvas, lamp)

        canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=(0, 2), pady=4)
        scroll.pack(side=tk.RIGHT, fill=tk.Y, padx=(0, 4), pady=4)

    def _build_adc_panel(self, panel: ttk.Labelframe) -> None:
        canvas = tk.Canvas(panel, borderwidth=0, highlightthickness=0, height=260)
        scroll = ttk.Scrollbar(panel, orient=tk.VERTICAL, command=canvas.yview)
        canvas.configure(yscrollcommand=scroll.set)

        holder = ttk.Frame(canvas)
        holder_window = canvas.create_window((0, 0), window=holder, anchor="nw")
        holder.bind(
            "<Configure>",
            lambda _e: canvas.configure(scrollregion=canvas.bbox("all")),
        )
        canvas.bind(
            "<Configure>",
            lambda e: canvas.itemconfigure(holder_window, width=e.width),
        )

        headers = ttk.Frame(holder)
        headers.grid(row=0, column=0, sticky=tk.EW, padx=6, pady=(6, 4))
        ttk.Label(headers, text="IDX", width=4).grid(row=0, column=0, sticky=tk.W)
        ttk.Label(headers, text="GPIO", width=7).grid(row=0, column=1, sticky=tk.W)
        ttk.Label(headers, text="Signal", width=16).grid(row=0, column=2, sticky=tk.W)
        ttk.Label(headers, text="ADC", width=12).grid(row=0, column=3, sticky=tk.W)
        ttk.Label(headers, text="Value", width=12).grid(row=0, column=4, sticky=tk.W)

        for row, (idx, gpio, label, source, _aliases) in enumerate(ADC_CHANNELS, start=1):
            line = ttk.Frame(holder, borderwidth=1, relief="groove")
            line.grid(row=row, column=0, sticky=tk.EW, padx=6, pady=1)
            line.columnconfigure(4, weight=1)

            ttk.Label(line, text=f"{idx:02d}", width=4).grid(row=0, column=0, sticky=tk.W, padx=(4, 2), pady=3)
            ttk.Label(line, text=gpio, width=7).grid(row=0, column=1, sticky=tk.W, pady=3)
            ttk.Label(line, text=label, width=16, anchor="w").grid(row=0, column=2, sticky=tk.W, pady=3)
            ttk.Label(line, text=source, width=12, anchor="w").grid(row=0, column=3, sticky=tk.W, pady=3)

            value_var = tk.StringVar(value="n/a")
            self.adc_value_vars[idx] = value_var
            ttk.Label(line, textvariable=value_var, anchor="w").grid(row=0, column=4, sticky=tk.EW, padx=(4, 6), pady=3)

        canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=(0, 2), pady=4)
        scroll.pack(side=tk.RIGHT, fill=tk.Y, padx=(0, 4), pady=4)

    def _build_din_panel(self, panel: ttk.Labelframe) -> None:
        # DIN now has 24 rows after adding PJ0-PJ2, so use a fixed-height
        # canvas with a scrollbar to avoid squeezing out the DOUT panel.
        canvas = tk.Canvas(panel, borderwidth=0, highlightthickness=0, height=320)
        scroll = ttk.Scrollbar(panel, orient=tk.VERTICAL, command=canvas.yview)
        canvas.configure(yscrollcommand=scroll.set)

        holder = ttk.Frame(canvas)
        holder_window = canvas.create_window((0, 0), window=holder, anchor="nw")
        holder.bind(
            "<Configure>",
            lambda _e: canvas.configure(scrollregion=canvas.bbox("all")),
        )
        canvas.bind(
            "<Configure>",
            lambda e: canvas.itemconfigure(holder_window, width=e.width),
        )

        for idx, gpio, name in DIN_PINS:
            row = ttk.Frame(holder)
            row.pack(fill=tk.X, padx=6, pady=1)

            ttk.Label(row, text=f"{idx:02d}", width=4).pack(side=tk.LEFT)
            ttk.Label(row, text=gpio, width=6).pack(side=tk.LEFT)
            ttk.Label(row, text=name, width=22, anchor="w").pack(side=tk.LEFT, fill=tk.X, expand=True)

            lamp_canvas = tk.Canvas(row, width=16, height=16, highlightthickness=0)
            lamp = lamp_canvas.create_oval(2, 2, 14, 14, fill="#6b7280", outline="#374151")
            lamp_canvas.pack(side=tk.RIGHT, padx=(2, 4))
            self.din_lamps[idx] = (lamp_canvas, lamp)

        canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=(0, 2), pady=4)
        scroll.pack(side=tk.RIGHT, fill=tk.Y, padx=(0, 4), pady=4)

    def _set_din_state(self, idx: int, state: int) -> None:
        if idx not in self.din_lamps:
            return
        lamp_canvas, lamp = self.din_lamps[idx]
        color = "#22c55e" if state else "#6b7280"
        lamp_canvas.itemconfigure(lamp, fill=color)

    def _apply_din_bitmap(self, bitmap: int) -> None:
        for idx, _gpio, _name in DIN_PINS:
            bit = 1 if (bitmap >> idx) & 0x1 else 0
            self._set_din_state(idx, bit)

    def _set_dout_state(self, idx: int, state: int) -> None:
        if idx not in self.dout_vars:
            return
        self.dout_vars[idx].set(1 if state else 0)
        lamp_canvas, lamp = self.dout_lamps[idx]
        color = "#22c55e" if state else "#6b7280"
        lamp_canvas.itemconfigure(lamp, fill=color)

    def _apply_dout_bitmap(self, bitmap: int) -> None:
        for idx, _gpio, _name in DOUT_PINS:
            bit = 1 if (bitmap >> idx) & 0x1 else 0
            self._set_dout_state(idx, bit)

    def _on_dout_toggle(self, idx: int) -> None:
        if idx not in CONTROL_OUTPUTS:
            return
        state = self.dout_vars[idx].get()
        self.send_protocol_line(f"dout {idx} {state}")

    def append_rx(self, message: str) -> None:
        text = getattr(self, "log_text", None)
        if text is None:
            return

        # 0) 指示灯模式变化
        m = IND_MODE_REGEX.search(message)
        if m:
            text.configure(state=tk.NORMAL)
            text.insert(tk.END, "    ind: {} -> {}\n".format(m["prev"], m["cur"]), "outdetail")
            self._trim_log(text); text.see(tk.END)
            text.configure(state=tk.DISABLED)
            return

        # 0) 状态迁移：S1: -> RUN (T2) / S2: -> STANDBY (T0) 等
        m = STATE_LINE_REGEX.search(message)
        if m:
            text.configure(state=tk.NORMAL)
            text.insert(tk.END, m.group(0).strip() + "\n", "state")
            self._need_full = True   # 紧跟的 out: 行要打印该状态的完整输出
            self._trim_log(text); text.see(tk.END)
            text.configure(state=tk.DISABLED)
            return

        # 按需求：输入（getdin 快照）不再显示
        if DIN_SNAPSHOT_REGEX.search(message):
            return

        # 1) DIN 变化：只打印变化明细，不打印位图
        m = DIN_EDGE_REGEX.search(message)
        if m:
            keep = [t for t in m["chg"].split()
                    if t.lstrip("+-") in SM_RELEVANT_DIN]
            if keep:
                text.configure(state=tk.NORMAL)
                text.insert(tk.END, "{} DIN: {}\n".format(m["sys"], " ".join(keep)), "out")
                self._trim_log(text); text.see(tk.END)
                text.configure(state=tk.DISABLED)
            return
        if False:
            chg = " ".join(t for t in m["chg"].split()
                           if t and "smart_ctrl_whs" not in t and "smart_ctrl_whs_search" not in t)
            if not chg:
                return
            text.configure(state=tk.NORMAL)
            text.insert(tk.END, "{} DIN: {}\n".format(m["sys"], chg), "out")
            self._trim_log(text)
            text.see(tk.END)
            text.configure(state=tk.DISABLED)
            return

        # 2) DOUT 变化：与上一拍比较，只打印变化的信号名
        m = OUT_STATE_REGEX.search(message)
        if m:
            cur = (int(m["r"], 16), int(m["l"], 16), int(m["d"], 16))
            prev = getattr(self, "_prev_out", None)
            self._prev_out = cur
            if getattr(self, "_need_full", False):
                self._need_full = False
                def hi_lo(mask, table, which):
                    want = "REL" if which == 0 else "LED"
                    hi = [n for b, n in sorted(table.items())
                          if (mask & (1 << b)) and n not in HIDDEN_DOUT
                          and _group_of(n) == want]
                    lo = [n for b, n in sorted(table.items())
                          if not (mask & (1 << b)) and n not in HIDDEN_DOUT
                          and _group_of(n) == want]
                    tag = "REL " if which == 0 else "LED "
                    return ("    {}HIGH: {}\n    {}LOW : {}".format(
                        tag, " ".join(hi) if hi else "(none)",
                        tag, " ".join(lo) if lo else "(none)"))
                text.configure(state=tk.NORMAL)
                text.insert(tk.END,
                            "{}\n{}\n    ind={}\n".format(
                                hi_lo(cur[0], DOUT_NAME_BY_BIT, 0),
                                hi_lo(cur[1], DOUT_NAME_BY_BIT, 1),
                                m["ind"]), "outdetail")
                self._prev_out = cur
                self._prev_ind = m["ind"]
                self._trim_log(text); text.see(tk.END)
                text.configure(state=tk.DISABLED)
                return

            if prev is None:
                return
            parts = []
            for idx, label, table in ((0, "REL", DOUT_NAME_BY_BIT),
                                      (1, "LED", DOUT_NAME_BY_BIT)):
                want = "REL" if idx == 0 else "LED"
                diff = _changed_names(prev[idx], cur[idx], table, want)
                if diff:
                    parts.append("{}: {}".format(label, diff))
            ind_prev = getattr(self, "_prev_ind", None)
            self._prev_ind = m["ind"]
            if ind_prev is not None and ind_prev != m["ind"]:
                parts.append("ind={}".format(m["ind"]))
            if not parts:
                return
            text.configure(state=tk.NORMAL)
            text.insert(tk.END, "{} [{}] {}\n".format(m["sys"], m["state"], " | ".join(parts)), "out")
            self._trim_log(text)
            text.see(tk.END)
            text.configure(state=tk.DISABLED)
            return

        # 3) ADC / AIN / 其它命令应答：不再显示
        return

        # ---- 以下为原逻辑（保留但不会执行）----
        m = OUT_REGEX.search(message)
        if m:
            text.configure(state=tk.NORMAL)
            text.insert(tk.END, message + "\n", "out")
            text.insert(
                tk.END,
                "    state={}  ind={}\n    relay=0x{}  led=0x{}  drv=0x{}\n".format(
                    m["state"], m["ind"], m["r"], m["l"], m["d"]),
                "outdetail",
            )
            self._trim_log(text)
            text.see(tk.END)
            text.configure(state=tk.DISABLED)
            return
        # ---- 结束 ----

        text.configure(state=tk.NORMAL)
        text.insert(tk.END, message + "\n", self._log_tag(message))
        # Trim while still in NORMAL state; delete is silently ignored in DISABLED state.
        self._trim_log(text)
        text.see(tk.END)
        text.configure(state=tk.DISABLED)

    def _log_tag(self, message: str) -> str:
        if message.startswith("[TX]"):
            return "tx"
        if message.startswith("[RX]"):
            return "rx"
        if message.startswith("[SYS]"):
            return "sys"
        if message.startswith("[ERR]"):
            return "err"
        return "log"

    def _trim_log(self, text: tk.Text) -> None:
        # When the text ends with a newline, end-1c reports "line_count + 1".
        # Remove extra lines in one delete call to avoid O(n^2) behavior.
        excess = int(text.index("end-1c").split(".")[0]) - (self.log_max_lines + 1)
        if excess > 0:
            text.delete("1.0", f"{excess + 1}.0")

    def clear_log(self) -> None:
        text = getattr(self, "log_text", None)
        if text is None:
            return
        text.configure(state=tk.NORMAL)
        text.delete("1.0", tk.END)
        text.configure(state=tk.DISABLED)

    def _extract_key_values(self, text: str) -> dict[str, str]:
        return {match.group(1): match.group(2) for match in KEY_VALUE_REGEX.finditer(text)}

    def _normalize_sensor_value(self, raw_value: str) -> str:
        value = raw_value.strip()
        if value.endswith("°C"):
            return value[:-2].strip()
        if value.endswith(" C"):
            return value[:-2].strip()
        if " V @" in value:
            return value.split(" V @", 1)[0].strip()
        if value.endswith(" V"):
            return value[:-2].strip()
        return value

    def _extract_sensor_value(self, text: str) -> Optional[tuple[str, str]]:
        # Firmware/log backends may prefix SENSOR records with timestamps or
        # severity tags, so don't require SENSOR to be at column zero.
        match = SENSOR_REGEX.search(text)
        if not match:
            return None
        return match.group(1), self._normalize_sensor_value(match.group(2))

    def _extract_ain_value(self, text: str) -> Optional[tuple[str, str]]:
        match = AIN_REGEX.search(text)
        if not match:
            return None
        return match.group(1), self._normalize_sensor_value(match.group(2))

    def _is_protocol_line(self, text: str) -> bool:
        if text.startswith(PROTO_PREFIXES) or FIRMWARE_LOG_PREFIX_REGEX.match(text):
            return True
        # help 输出项通常是缩进开头
        if text.startswith("  "):
            return True
        pairs = self._extract_key_values(text)
        if pairs and any(key.lower() in PROTOCOL_KEYWORDS for key in pairs):
            return True
        sensor = self._extract_sensor_value(text)
        if sensor and sensor[0].lower() in PROTOCOL_KEYWORDS:
            return True
        ain = self._extract_ain_value(text)
        if ain and ain[0].lower() in ADC_ALIAS_TO_INDEXES:
            return True
        return False

    def _update_info_summary(self, text: str) -> None:
        pairs = self._extract_key_values(text)
        sensor = self._extract_sensor_value(text)
        ain = self._extract_ain_value(text)

        if text.startswith("state="):
            self.info_state_var.set(text)
        elif text.startswith("temp1="):
            self.info_temp_var.set(text)
        elif text.startswith("pdc0="):
            self.info_power_var.set(text)
        elif text.startswith("ac="):
            self.info_ac_var.set(text)

        if "dout" in pairs:
            match = DOUT_REGEX.match(text)
            if match:
                try:
                    bitmap = int(match.group(1), 16)
                except ValueError:
                    return
                self._apply_dout_bitmap(bitmap)

        if "din" in pairs:
            match = DIN_REGEX.match(text)
            if match:
                try:
                    bitmap = int(match.group(1), 16)
                except ValueError:
                    return
                self._apply_din_bitmap(bitmap)

        self._apply_adc_values(pairs)
        if sensor is not None:
            self._apply_adc_values({sensor[0]: sensor[1]})
        if ain is not None:
            self._apply_adc_values({ain[0]: ain[1]})

    def _set_adc_value(self, idx: int, value: str) -> None:
        value_var = self.adc_value_vars.get(idx)
        if value_var is None:
            return
        value_var.set(value)

    def _apply_adc_values(self, pairs: dict[str, str]) -> None:
        for key, value in pairs.items():
            indexes = ADC_ALIAS_TO_INDEXES.get(key.lower())
            if not indexes:
                continue
            for idx in indexes:
                self._set_adc_value(idx, value)

    def _parse_int(self, raw: str, min_v: int, max_v: int, field_name: str, base: int = 10) -> Optional[int]:
        try:
            value = int(raw.strip(), base)
        except ValueError:
            messagebox.showerror("Invalid Parameter", f"{field_name} is not a valid integer")
            return None
        if value < min_v or value > max_v:
            messagebox.showerror("Invalid Parameter", f"{field_name} must be in the range {min_v}..{max_v}")
            return None
        return value

    def _validate_channel(self, raw: str, field_name: str) -> Optional[int]:
        return self._parse_int(raw, 0, 1, field_name)

    def clear_rx(self) -> None:
        pass

    def refresh_ports(self, auto_select: bool) -> None:
        ports = sorted_ports()
        devices = [p.device for p in ports]
        self.port_combo["values"] = devices

        if not devices:
            self.status_var.set("No serial devices detected")
            self.port_var.set("")
            return

        current = self.port_var.get().strip()
        if current in devices:
            return

        if auto_select:
            self.port_var.set(devices[0])
        elif not current:
            self.port_var.set(devices[0])

    def connect(self) -> None:
        if self.ser and self.ser.is_open:
            return

        port = self.port_var.get().strip()
        if not port:
            messagebox.showwarning("Warning", "Select a serial port first")
            return

        try:
            baud = int(self.baud_var.get().strip())
        except ValueError:
            messagebox.showerror("Error", "Baud rate must be an integer")
            return

        try:
            self.ser = serial.Serial(port, baudrate=baud, timeout=0.2)
        except Exception as exc:
            self.status_var.set(f"Connection failed: {exc}")
            return

        self.stop_event.clear()
        self.reader_thread = threading.Thread(target=self._reader_loop, daemon=True)
        self.reader_thread.start()

        self.connect_btn.configure(state=tk.DISABLED)
        self.disconnect_btn.configure(state=tk.NORMAL)
        self.status_var.set(f"Connected {port} @ {baud}")
        self.append_rx(f"[SYS] Connected {port} @ {baud}")
        self.send_protocol_line("info", log_tx=False)
        self.send_protocol_line("ain raw", log_tx=False)
        if self.din_query_enabled:
            self.query_din(log_tx=False, auto=True)

    def disconnect(self) -> None:
        was_connected = self.ser is not None and self.ser.is_open
        self.stop_event.set()

        if self.ser is not None:
            try:
                self.ser.close()
            except Exception:
                pass

        self.ser = None
        self.connect_btn.configure(state=tk.NORMAL)
        self.disconnect_btn.configure(state=tk.DISABLED)
        self.status_var.set("Disconnected")
        if was_connected:
            self.append_rx("[SYS] Disconnected")

    def _reader_loop(self) -> None:
        while not self.stop_event.is_set():
            if self.ser is None:
                break
            try:
                data = self.ser.readline()
                if data:
                    text = data.decode("utf-8", errors="replace").rstrip("\r\n")
                    if text:
                        self.rx_queue.put(text)
            except Exception as exc:
                self.rx_queue.put(f"ERR read: {exc}")
                self.stop_event.set()
                break

    def _schedule_ui_queue_poll(self) -> None:
        try:
            while True:
                line = self.rx_queue.get_nowait()
                if self.pending_din_probe and line.startswith("ERR unknown command"):
                    self.din_query_enabled = False
                    self.pending_din_probe = False
                    self.append_rx("[SYS] Firmware does not implement getdin; DIN auto polling has been disabled")
                    continue
                if line.startswith("din="):
                    self.pending_din_probe = False
                is_proto = self._is_protocol_line(line)
                if (not self.only_proto_var.get()) or is_proto:
                    prefix = "[RX] " if is_proto else "[LOG] "
                    self.append_rx(prefix + line)
                # Parse telemetry on every line; log prefixes (including ANSI
                # color codes) can otherwise make protocol-line detection miss it.
                self._update_info_summary(line)
                if line.startswith("ERR read:"):
                    self.append_rx("[ERR] Serial read failure; connection closed")
                    self.disconnect()
        except queue.Empty:
            pass
        self.root.after(100, self._schedule_ui_queue_poll)

    def _schedule_auto_connect(self) -> None:
        if self.auto_detect_var.get() and not (self.ser and self.ser.is_open):
            self.refresh_ports(auto_select=True)
            if self.port_var.get().strip():
                self.connect()

        self.auto_timer_id = self.root.after(1500, self._schedule_auto_connect)

    def _schedule_status_poll(self) -> None:
        if self.ser and self.ser.is_open:
            self.send_protocol_line("info", log_tx=False)
            self.send_protocol_line("ain raw", log_tx=False)
            if self.din_query_enabled:
                self.query_din(log_tx=False, auto=True)
        self.poll_timer_id = self.root.after(1200, self._schedule_status_poll)

    def query_din(self, log_tx: bool, auto: bool) -> None:
        if auto and not self.din_query_enabled:
            return
        self.pending_din_probe = True
        self.send_protocol_line("getdin", log_tx=log_tx)

    def query_din_manual(self) -> None:
        self.query_din(log_tx=True, auto=False)

    def _send_raw_text(self, text: str, log_tx: bool = True) -> None:
        if not (self.ser and self.ser.is_open):
            messagebox.showwarning("Warning", "Serial port is not connected")
            return

        lines = [item.strip("\r") for item in text.splitlines() if item.strip()]
        if not lines:
            return

        payload = "\r\n".join(lines) + "\r\n"
        data = payload.encode("ascii", errors="replace")
        try:
            self.ser.write(data)
            if log_tx:
                for line in lines:
                    self.append_rx(f"[TX] {line}")
        except Exception as exc:
            self.append_rx(f"[ERR] Send failed: {exc}")
            self.disconnect()

    def send_protocol_line(self, line: str, log_tx: bool = True) -> None:
        self._send_raw_text(line, log_tx=log_tx)

    def send_doutall(self) -> None:
        raw = self.doutall_var.get().strip()
        try:
            value = int(raw, 0)
        except ValueError:
            messagebox.showerror("Invalid Parameter", "doutall must be a hexadecimal or decimal integer")
            return
        if value < 0 or value > 0xFFFFFFFFFFFFFFFF:
            messagebox.showerror("Invalid Parameter", "doutall must be in the range 0..0xFFFFFFFFFFFFFFFF")
            return
        self.send_protocol_line(f"doutall 0x{value:016X}")

    def send_dac(self) -> None:
        mv = self._parse_int(self.dac_mv_var.get(), 0, 4095, "dac")
        if mv is None:
            return
        self.send_protocol_line(f"dac {mv}")

    def send_dacwv(self) -> None:
        flag = self._parse_int(self.dacwv_var.get(), 0, 1, "dacwv")
        if flag is None:
            return
        self.send_protocol_line(f"dacwv {flag}")

    def send_pwm(self) -> None:
        ch = self._validate_channel(self.pwm_ch_var.get(), "pwm ch")
        if ch is None:
            return
        freq = self._parse_int(self.pwm_freq_var.get(), 1, 20000, "pwm freq")
        if freq is None:
            return
        duty = self._parse_int(self.pwm_duty_var.get(), 0, 100, "pwm duty")
        if duty is None:
            return
        self.send_protocol_line(f"pwm {ch} {freq} {duty}")

    def send_pwmoff(self) -> None:
        ch = self._validate_channel(self.pwmoff_ch_var.get(), "pwmoff ch")
        if ch is None:
            return
        self.send_protocol_line(f"pwmoff {ch}")

    def on_close(self) -> None:
        if self.auto_timer_id is not None:
            self.root.after_cancel(self.auto_timer_id)
        if self.poll_timer_id is not None:
            self.root.after_cancel(self.poll_timer_id)
        self.disconnect()
        self.root.destroy()


def main() -> int:
    root = tk.Tk()
    app = SerialGuiApp(root)
    _ = app
    app._schedule_status_poll()
    root.mainloop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
