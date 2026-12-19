#!/usr/bin/env python3
"""从 LVGL 自带的 lv_conf_template.h 生成本项目的 lv_conf.h：只改需要的项，宏名对不上就报错。"""
import re
import sys

src_path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/lvgl/lv_conf_template.h"
dst_path = sys.argv[2] if len(sys.argv) > 2 else "lv_conf.h"

src = open(src_path, encoding="utf-8").read()

m = re.search(r'^#if 0[^\n]*$', src, re.M)
if not m:
    sys.exit("template start marker not found")
src = src[:m.start()] + "#if 1" + src[m.end():]

opts = {
    "LV_COLOR_DEPTH": "16",
    "LV_COLOR_16_SWAP": "0",
    "LV_MEM_CUSTOM": "1",                       # 用系统 malloc，不用 LVGL 自己的内存池
    "LV_DISP_DEF_REFR_PERIOD": "33",           # 最高约 30 帧/秒
    "LV_INDEV_DEF_READ_PERIOD": "30",
    "LV_TICK_CUSTOM": "0",                     # 主循环里自己 lv_tick_inc
    "LV_DRAW_COMPLEX": "1",
    "LV_IMG_CACHE_DEF_SIZE": "0",
    "LV_USE_PERF_MONITOR": "0",
    "LV_USE_MEM_MONITOR": "0",
    "LV_USE_USER_DATA": "1",
    "LV_FONT_MONTSERRAT_14": "1",
    "LV_FONT_DEFAULT": "&lv_font_montserrat_14",
    "LV_USE_GIF": "1",
    "LV_USE_FREETYPE": "0",
    "LV_USE_QRCODE": "0",
    "LV_USE_SNAPSHOT": "0",
    "LV_USE_IMGFONT": "0",
    # 不用任何主题：所有控件都显式设样式。这样也没有主题自带的阴影（阴影重绘很慢）
    "LV_USE_THEME_DEFAULT": "0",
    "LV_USE_THEME_BASIC": "0",
    "LV_USE_THEME_MONO": "0",
    # 用不到的控件全部关掉，减小体积和编译时间
    "LV_USE_TILEVIEW": "1",
    "LV_USE_BTN": "1",
    "LV_USE_LABEL": "1",
    "LV_USE_IMG": "1",
    "LV_USE_ARC": "1",
    "LV_USE_BAR": "0",
    "LV_USE_BTNMATRIX": "0",
    "LV_USE_CHECKBOX": "0",
    "LV_USE_DROPDOWN": "0",
    "LV_USE_LINE": "0",
    "LV_USE_ROLLER": "0",
    "LV_USE_SLIDER": "0",
    "LV_USE_SWITCH": "0",
    "LV_USE_TEXTAREA": "0",
    "LV_USE_TABLE": "0",
    "LV_USE_ANIMIMG": "0",
    "LV_USE_CALENDAR": "0",
    "LV_USE_CHART": "0",
    "LV_USE_COLORWHEEL": "0",
    "LV_USE_IME_PINYIN": "0",
    "LV_USE_KEYBOARD": "0",
    "LV_USE_LED": "0",
    "LV_USE_LIST": "0",
    "LV_USE_MENU": "0",
    "LV_USE_METER": "0",
    "LV_USE_MSGBOX": "0",
    "LV_USE_SPAN": "0",
    "LV_USE_SPINBOX": "0",
    "LV_USE_SPINNER": "0",
    "LV_USE_TABVIEW": "0",
    "LV_USE_WIN": "0",
    "LV_USE_FLEX": "0",
    "LV_USE_GRID": "0",
}

missing = []
for name, val in opts.items():
    pat = re.compile(r"^(#define[ \t]+%s)[ \t]+[^\n]*$" % re.escape(name), re.M)
    if not pat.search(src):
        missing.append(name)
        continue
    src = pat.sub(lambda mm, v=val: mm.group(1) + " " + v, src, count=1)

open(dst_path, "w", encoding="utf-8", newline="\n").write(src)
print("lv_conf.h written; missing names: %s" % (missing or "none"))
if missing:
    sys.exit(1)
