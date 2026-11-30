"""Монтажная схема терминала: ESP32-S3, INMP441, MAX98357A, кнопка (hardware/wiring.md).

  python hardware/schematics/terminal.py   →  terminal.svg и terminal.png рядом
"""

from pathlib import Path

import schemdraw
import schemdraw.elements as elm

schemdraw.use("matplotlib")
OUT = Path(__file__).resolve().parent
P = elm.IcPin
MIC, SPK, PWR, BTN, ADC = "seagreen", "royalblue", "firebrick", "purple", "darkorange"


def ic(name, pins, center, size, **kw):
    """Блок модуля. pins: (подпись, сторона, якорь); на боковых сторонах — снизу вверх."""
    return elm.Ic(pins=[P(name=n, side=s, anchorname=a) for n, s, a in pins],
                  size=size, label=name, **kw).right().anchor("center").at(center)


def wire(d, a, b, color, xm=None):
    """Провод от вывода a к выводу b: горизонталь — вертикаль (на xm) — горизонталь."""
    xm = (a[0] + b[0]) / 2 if xm is None else xm
    for p, q in (((a[0], a[1]), (xm, a[1])), ((xm, a[1]), (xm, b[1])), ((xm, b[1]), (b[0], b[1]))):
        if p != q:
            d += elm.Line().at(p).to(q).color(color)


with schemdraw.Drawing(show=False) as d:
    d.config(fontsize=11, unit=2.5)

    esp = ic("ESP32-S3\nN16R8",
             [("3V3", "top", "v33"), ("GND", "bottom", "gnd"),
              ("GPIO6", "left", "g6"), ("GPIO5", "left", "g5"), ("GPIO4", "left", "g4"),
              ("GPIO8", "right", "g8"), ("GPIO1", "right", "g1"), ("GPIO2", "right", "g2"),
              ("GPIO17", "right", "g17"), ("GPIO16", "right", "g16"),
              ("GPIO15", "right", "g15"), ("GPIO7", "right", "g7")],
             (0, 0), (7, 8))
    d += esp
    d += elm.Label().at((0, -1.6)).label("встроенный WS2812 — GPIO48\nлевый USB-C — прошивка (COM4)", fontsize=9)

    mic = ic("INMP441\nмикрофон",
             [("VDD", "top", "vdd"), ("GND", "bottom", "gnd"), ("L/R", "bottom", "lr"),
              ("SD", "right", "sd"), ("SCK", "right", "sck"), ("WS", "right", "ws")],
             (-10.5, -1.0), (4.8, 5.6), edgepadW=1.4, edgepadH=1.0)
    d += mic

    amp = ic("MAX98357A\nусилитель",
             [("Vin", "top", "vin"), ("GND", "bottom", "gnd"),
              ("SD", "left", "sd"), ("BCLK", "left", "bclk"), ("LRC", "left", "lrc"), ("DIN", "left", "din"),
              ("OUT−", "right", "outn"), ("OUT+", "right", "outp")],
             (11.5, 1.8), (4.8, 4.4))
    d += amp

    # --- микрофон: I2S#0 ---
    wire(d, mic.ws, esp.g4, MIC)
    wire(d, mic.sck, esp.g5, MIC)
    wire(d, mic.sd, esp.g6, MIC)
    d += elm.Wire("|-").at(mic.vdd).to((esp.v33[0], esp.v33[1] + 1.2)).color(PWR)
    d += elm.Line().at(esp.v33).to((esp.v33[0], esp.v33[1] + 1.2)).color(PWR)
    d += elm.Dot().at((esp.v33[0], esp.v33[1] + 1.2))
    d += elm.Line().at((esp.v33[0], esp.v33[1] + 1.2)).up().length(0.8).color(PWR)
    d += elm.Dot(open=True).label("3.3 В от TPS63020\n(power.png)", loc="top", fontsize=10)
    yb = mic.gnd[1] - 0.8
    d += elm.Line().at(mic.gnd).to((mic.gnd[0], yb))
    d += elm.Line().at(mic.lr).to((mic.lr[0], yb))
    d += elm.Line().at((mic.gnd[0], yb)).to((mic.lr[0], yb))
    d += elm.Ground().at(((mic.gnd[0] + mic.lr[0]) / 2, yb))
    d += elm.Label().at((mic.lr[0] + 0.3, yb + 0.35)).label("L/R на GND = левый канал", fontsize=9, halign="left")

    # --- усилитель: I2S#1 ---
    wire(d, esp.g7, amp.din, SPK)
    wire(d, esp.g15, amp.lrc, SPK)
    wire(d, esp.g16, amp.bclk, SPK)
    wire(d, esp.g17, amp.sd, SPK)
    d += elm.Line().at(amp.vin).up().length(1.0).color(PWR)
    d += elm.Dot(open=True).label("VSYS (от банок, power.png)\nсейчас: 5V платы", loc="top", fontsize=10)
    d += elm.Line().at(amp.gnd).down().length(0.6)
    d += elm.Ground()
    d += elm.Line().at(amp.outp).right().length(0.8)
    spk = elm.Speaker().right().anchor("in1")
    d += spk.label("4 Ом", loc="top")
    d += elm.Wire("-|").at(amp.outn).to(spk.in2)
    d += elm.Label().at((amp.outp[0] + 0.2, amp.outn[1] - 0.6)).label("оба выхода активные —\nни один не на GND", fontsize=9, halign="left")
    d += elm.Label().at((amp.gnd[0] + 0.5, amp.gnd[1] - 1.5)).label("SD: HIGH = вкл, LOW = mute\nGAIN не подключать (9 дБ)", fontsize=9, halign="left")

    # --- кнопка PTT и входы контроля батареи ---
    x_out = esp.g2[0] + 1.6
    d += elm.Line().at(esp.g2).to((x_out, esp.g2[1])).color(BTN)
    d += elm.Button().right().label("PTT", loc="top").color(BTN)
    d += elm.Ground().color(BTN)
    d += elm.Line().at(esp.g1).to((x_out, esp.g1[1])).color(ADC)
    d += elm.Dot(open=True).label("напряжение банок (power.png)", loc="right", halign="left", fontsize=10)
    d += elm.Label().at((esp.g8[0] + 0.3, esp.g8[1])).label("свободен", halign="left", fontsize=9)

    d += elm.Line().at(esp.gnd).down().length(0.6)
    d += elm.Ground()

    d += elm.Label().at((-12.5, -7.6)).label(
        "Все GND общие (на плате питания — OUT− TP4056).   Зелёный — I2S#0 микрофона, синий — I2S#1 усилителя: "
        "тактовые линии у них раздельные, не объединять.\n"
        "Не использовать: GPIO19/20 (USB), 26–37 (flash и PSRAM), 0/3/45/46 (strapping), 48 (RGB).",
        halign="left", valign="top", fontsize=10)

    d.save(str(OUT / "terminal.svg"))
    d.save(str(OUT / "terminal.png"), dpi=130)
print("ok:", OUT / "terminal.png")
