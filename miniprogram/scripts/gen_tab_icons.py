#!/usr/bin/env python3
"""
生成 tabBar 图标 → assets/icons/tab/*.png

为什么要有脚本而不是直接塞 6 张图：
    tabBar 只吃 PNG（不支持 SVG），而三组图标必须同风格——线宽、圆角、留白任何一处不一致，
    底栏就会显得「三个图标不是一套的」。把几何写成代码，改一处即六张同步。

画法：
    4 倍画布（384×384）上直接按 96 网格坐标落笔，线宽 24（= 96 下 6px），
    再 LANCZOS 降到 96×96 得到抗锯齿边缘。

为什么不先画实心再腐蚀出描边：
    试过。腐蚀半径等于线宽时，气泡尾巴那种比线宽还窄的细节会被整条吃没，
    屋檐这类尖角也会断口 —— 出来是一张缺口地图。逐笔描边是唯一稳的路子。
    挖空（门洞、太阳、山）另走「蒙版相减」，那是实心图形的活。

线宽 6px @96 对应 Phosphor 在 256 网格里的 16px（同为 6.25%），视觉重量与其 regular 一致。
颜色两套：#8E8E93 未选中、#1C1C1E 选中（与 app.json tabBar 的 color/selectedColor 同源）。

用法：python3 scripts/gen_tab_icons.py
"""
import os

from PIL import Image, ImageChops, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT = os.path.join(ROOT, "assets", "icons", "tab")

S = 4                    # 超采样倍数
N = 96                   # tabBar 图标边长（微信推荐 81~96，取 96 高清屏不糊）
CANVAS = N * S
LW = 24                  # 线宽：4 倍画布下 24 → 96 下 6px

COLOR_OFF = (0x8E, 0x8E, 0x93)   # 未选中
COLOR_ON = (0x1C, 0x1C, 0x1E)    # 选中


def sc(v):
    """96 网格坐标 → 画布坐标"""
    return int(round(v * S))


def blank():
    return Image.new("L", (CANVAS, CANVAS), 0)


def poly(d, points, **kw):
    d.polygon([(sc(x), sc(y)) for x, y in points], **kw)


def line(d, points, **kw):
    d.line([(sc(x), sc(y)) for x, y in points], **kw)


def box(d, l, t, r, b, **kw):
    d.rounded_rectangle((sc(l), sc(t), sc(r), sc(b)), **kw)


# ---------------------------------------------------------------- 图形

def house(filled):
    """
    屋形五边形（底边开口，房子是坐在地上的，画了横线像信封）+ 门。
    门洞在实心版里挖穿到底，读起来才是「门」而不是「窗户」。
    """
    body = [(24, 81), (24, 43), (48, 16), (72, 43), (72, 81)]
    door = (40, 59, 56, 84)

    if filled:
        m = blank()
        poly(ImageDraw.Draw(m), body, fill=255)
        hole = blank()
        box(ImageDraw.Draw(hole), *door, radius=sc(3), fill=255)
        return ImageChops.subtract(m, hole)

    m = blank()
    d = ImageDraw.Draw(m)
    line(d, body, fill=255, width=LW, joint="curve")
    line(d, [(40, 81), (40, 59), (56, 59), (56, 81)], fill=255, width=LW, joint="curve")
    return m


def picture(filled):
    """
    圆角画框 + 太阳 + 山。
    太阳是**实心圆点**不是圆环：直径 10 与线宽 6 的环会糊成一个墨团。
    """
    frame = (13, 20, 83, 76)
    sun = (29, 32, 39, 42)
    hill = [(15, 70), (15, 68), (38, 47), (52, 60), (63, 50), (81, 67), (81, 70)]

    if filled:
        m = blank()
        box(ImageDraw.Draw(m), *frame, radius=sc(9), fill=255)
        hole = blank()
        hd = ImageDraw.Draw(hole)
        hd.ellipse([sc(v) for v in sun], fill=255)
        poly(hd, hill, fill=255)
        # 挖空区留 6px 实边，否则山的缺口会把下边框整条吃掉，看着像信封
        return ImageChops.subtract(m, hole)

    m = blank()
    d = ImageDraw.Draw(m)
    box(d, *frame, radius=sc(9), outline=255, width=LW)
    d.ellipse([sc(v) for v in sun], fill=255)
    line(d, [(17, 68), (38, 47), (52, 60), (63, 50), (79, 67)], fill=255, width=LW, joint="curve")
    return m


def chat(filled):
    """
    气泡 + 左下尾巴。
    描边版要先把底边中段擦掉再接尾巴 —— 不擦就成「气泡上贴了个三角形」，
    尾巴与内腔不连通，一眼假。
    """
    bubble = (13, 15, 83, 63)
    tail = [(31, 55), (31, 80), (47, 60)]

    m = blank()
    d = ImageDraw.Draw(m)
    if filled:
        box(d, *bubble, radius=sc(12), fill=255)
        poly(d, tail, fill=255)
        return m

    box(d, *bubble, radius=sc(12), outline=255, width=LW)
    # 擦底边开口（x 29~47 落在底边直线段内，不碰左下圆角）
    d.rectangle((sc(29), sc(56), sc(47), sc(70)), fill=0)
    # 斜边终点扎进底边线带（(50,64) 在底边 60~66 内），端点被盖住 ——
    # 收在开口边缘上会露出平头端点，放大后是一个刺眼的白三角
    line(d, [(30, 58), (30, 80)], fill=255, width=LW)
    line(d, [(30, 80), (50, 64)], fill=255, width=LW, joint="curve")
    return m


SHAPES = {
    "house": house,
    "image": picture,
    "chat": chat,
}


# ---------------------------------------------------------------- 输出

def render(mask, color):
    """灰度蒙版按颜色着色到透明底，再降采样"""
    out = Image.new("RGBA", (CANVAS, CANVAS), color + (0,))
    out.putalpha(mask)
    return out.resize((N, N), Image.LANCZOS)


def main():
    os.makedirs(OUT, exist_ok=True)
    for name, build in SHAPES.items():
        for suffix, color, filled in (
            ("", COLOR_OFF, False),
            ("-fill", COLOR_ON, True),
        ):
            img = render(build(filled), color)
            path = os.path.join(OUT, name + suffix + ".png")
            img.save(path, optimize=True)
            print("wrote", os.path.relpath(path, ROOT), img.size)


if __name__ == "__main__":
    main()
