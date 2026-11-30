"""Принципиальная схема автономного питания терминала (hardware/battery.md).

  python hardware/schematics/power.py   →  power.svg и power.png рядом
"""

from pathlib import Path

import schemdraw
import schemdraw.elements as elm

schemdraw.use("matplotlib")
OUT = Path(__file__).resolve().parent
P = elm.IcPin

Y_IN, Y_SYS, Y_GND = 11, 7.5, 0          # шины: USB 5 В (IN+), VSYS, общая земля
X0, X1 = -5, 46.8
RED, ORANGE = "firebrick", "darkorange"


def tap(d, x, y):
    d += elm.Dot().at((x, y))


def ic(name, pins, center, size=(2.4, 2.4)):
    """Блок модуля. pins: (подпись, сторона, якорь); на боковых сторонах — снизу вверх."""
    return elm.Ic(pins=[P(name=n, side=s, anchorname=a) for n, s, a in pins],
                  size=size, label=name).right().anchor("center").at(center)


with schemdraw.Drawing(show=False) as d:
    d.config(fontsize=11, unit=2.5)

    # --- шины ---
    d += elm.Line().at((X0, Y_IN)).to((13, Y_IN)).color(RED)
    d += elm.Line().at((10, Y_SYS)).to((31, Y_SYS)).color(ORANGE)
    d += elm.Line().at((X0, Y_GND)).to((X1, Y_GND))
    d += elm.Label().at((X0 + 0.3, Y_IN + 0.45)).label("USB 5 В  (IN+)", halign="left", color=RED)
    d += elm.Label().at((15.6, Y_SYS + 0.45)).label("VSYS  2.7–4.7 В", halign="left", color=ORANGE)
    d += elm.Label().at((X0 + 0.3, Y_GND - 0.5)).label("GND  (= OUT− TP4056 = IN−)", halign="left")

    # --- вход USB ---
    d += elm.Dot(open=True).at((X0, Y_IN)).label("USB-C\n5 В 2 А", loc="left", halign="right")
    d += elm.Dot(open=True).at((X0, Y_GND)).label("USB GND", loc="left", halign="right")

    # --- зарядник TP4056 с защитой ---
    tp = ic("TP4056\n+ DW01\n(защита)",
            [("IN+", "top", "inp"), ("IN−", "bottom", "inn"),
             ("B−", "left", "bn"), ("B+", "left", "bp"),
             ("OUT−", "right", "outn"), ("OUT+", "right", "outp")],
            (4.5, 3.4), size=(4, 4))
    d += tp
    d += elm.Line().at(tp.inp).to((tp.inp[0], Y_IN))
    tap(d, tp.inp[0], Y_IN)
    d += elm.Line().at(tp.inn).to((tp.inn[0], Y_GND))
    tap(d, tp.inn[0], Y_GND)
    d += elm.Line().at(tp.outn).to((6.8, tp.outn[1]))
    d += elm.Line().at((6.8, tp.outn[1])).to((6.8, Y_GND))
    tap(d, 6.8, Y_GND)

    # --- банки: только на B+ / B−, к общей земле не подключаются ---
    for bx in (-1.0, 1.0):
        d += elm.Line().at(tp.bp).to((bx, tp.bp[1]))
        d += elm.Line().at(tp.bn).to((bx, tp.bn[1]))
        d += elm.Battery().at((bx, tp.bp[1])).to((bx, tp.bn[1]))   # начало элемента = плюс
        tap(d, bx, tp.bp[1])
        tap(d, bx, tp.bn[1])
    d += elm.Label().at((0, tp.bn[1] - 1.1)).label("2 × 18650\nпараллельно", fontsize=10)

    # --- «ИЛИ» на двух диодах Шоттки: VSYS питает тот, у кого напряжение выше ---
    d += elm.Line().at(tp.outp).to((10, tp.outp[1]))
    tap(d, 8.4, tp.outp[1])
    d += elm.Dot(open=True).at((8.4, tp.outp[1] - 1.2)).label("OUT+\n(к GPIO1)", loc="bottom", fontsize=9)
    d += elm.Line().at((8.4, tp.outp[1])).to((8.4, tp.outp[1] - 1.2))
    d += elm.Schottky().at((10, tp.outp[1])).to((10, Y_SYS)).label("30SQ050\nот банок", loc="bottom", fontsize=10)
    d += elm.Schottky().at((13, Y_IN)).to((13, Y_SYS)).label("30SQ050\nот сети", loc="bottom", fontsize=10)
    tap(d, 13, Y_IN)
    tap(d, 13, Y_SYS)

    # --- электролит у усилителя ---
    d += elm.Capacitor(polar=True).at((15, Y_SYS)).to((15, Y_GND)).label("470–1000 мкФ\n≥10 В", loc="bottom")
    tap(d, 15, Y_SYS)
    tap(d, 15, Y_GND)

    # --- MAX98357A напрямую от VSYS ---
    amp = ic("MAX98357A", [("Vin", "top", "vin"), ("GND", "bottom", "gnd"), ("OUT±", "right", "out")],
             (20, 3.2), size=(5, 2.4))
    d += amp
    d += elm.Line().at(amp.vin).to((amp.vin[0], Y_SYS))
    tap(d, amp.vin[0], Y_SYS)
    d += elm.Line().at(amp.gnd).to((amp.gnd[0], Y_GND))
    tap(d, amp.gnd[0], Y_GND)
    d += elm.Line().at(amp.out).right().length(0.8)
    d += elm.Speaker().right().anchor("in1").label("4 Ом", loc="top")

    # --- MT3608: 5 В для ESP32 (дальше 3.3 В делает стабилизатор платы) ---
    dc = ic("MT3608\n→ 5.0 В", [("VIN", "top", "vin"), ("GND", "bottom", "gnd"), ("VOUT", "right", "vout")],
            (30, 3.2), size=(5, 2.4))
    d += dc
    d += elm.Line().at(dc.vin).to((dc.vin[0], Y_SYS))
    tap(d, dc.vin[0], Y_SYS)
    d += elm.Line().at(dc.gnd).to((dc.gnd[0], Y_GND))
    tap(d, dc.gnd[0], Y_GND)
    d += elm.Line().at(dc.vout).right().length(1.0)
    d += elm.Dot(open=True).label("ESP32 пин 5V\n(выставить 5.0 В\nдо подключения!)", loc="right", halign="left", fontsize=10)

    # --- делитель OUT+ → GPIO1 (напряжение банок, при сети и без) ---
    xa, ya, ytop = 40, 3.75, Y_SYS
    d += elm.Dot(open=True).at((xa, ytop)).label("OUT+", loc="top")
    d += elm.Resistor().at((xa, ytop)).to((xa, ya)).label("1 МОм", loc="bottom")
    d += elm.Resistor().at((xa, ya)).to((xa, Y_GND)).label("1 МОм", loc="bottom")
    tap(d, xa, Y_GND)
    tap(d, xa, ya)
    d += elm.Line().at((xa, ya)).to((xa + 1.6, ya))
    d += elm.Capacitor().at((xa + 1.6, ya)).to((xa + 1.6, Y_GND)).label("100 нФ", loc="bottom")
    tap(d, xa + 1.6, ya)
    tap(d, xa + 1.6, Y_GND)
    d += elm.Line().at((xa + 1.6, ya)).to((xa + 2.6, ya))
    d += elm.Dot(open=True).label("GPIO1", loc="right", halign="left")

    d += elm.Label().at((X0 - 2.5, -2.4)).label(
        "Сеть есть: VSYS ≈ 4.6 В через диод от сети, диод от банок заперт — банки только заряжаются.\n"
        "Сети нет: VSYS питается от банок через второй диод (банка − 0.35 В), без паузы и перезагрузки.\n"
        "B− к общей земле НЕ подключать — обходит защиту DW01. Земля системы — OUT− (на модуле он соединён с IN−).",
        halign="left", valign="top", fontsize=10)

    d.save(str(OUT / "power.svg"))
    d.save(str(OUT / "power.png"), dpi=130)
print("ok:", OUT / "power.png")
