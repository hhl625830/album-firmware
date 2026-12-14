# 界面字库

不是全字库：只含项目文案用到的字。**新增界面文案必须先补字集再重生成，否则屏上是方块。**

源字体用 macOS 自带 `Arial Unicode.ttf`（唯一可用的本地 .ttf 中文；Hiragino / PingFang 是 .ttc，
`lv_font_conv` 不支持 `ttcf` 签名）。

## 生成

在 `firmware/` 目录下执行（glob 与输出路径都相对该目录）：

```bash
# 1) 从代码里抽出全部非 ASCII 可见字符（含本目录外所有 .c/.h 的字面量），再并入新增固定文案
python3 - <<'PY'
import re, glob
chars = set()
for pat in ('components/**/*.c', 'components/**/*.h', 'main/*.c'):
    for f in glob.glob(pat, recursive=True):
        if '/app_display/fonts/' in f:
            continue
        # 用 (?:[^"\\]|\\.)* 而不是 [^"\\]*：后者遇到转义引号 \" 会提前截断，
        # 漏掉整条字符串里的字（例如 prov_http.c 的配对码表单含「扫」）。
        for m in re.finditer(r'"((?:[^"\\\n]|\\.)*)"', open(f, encoding='utf-8').read()):
            for ch in m.group(1):
                # ASCII 0x20-0x7E 由 --range 覆盖。这里收全部非 ASCII 字符：
                # 只收 \u4e00-\u9fff 会漏掉文案里的全角标点（，？。（）：；、· 等），
                # 它们和汉字一样会在屏上画成方块。
                if ord(ch) > 0x7E and ch.isprintable():
                    chars.add(ch)
# 已规划但尚未写进字符串字面量的文案用字（V1.9 T36：「正在搜索 / 再扫一次」等）。
# 源码落地后可从这里移除；保留是幂等的，多一个字不会画错，少一个字就是方块。
chars.update('搜')
open('/tmp/cjk_charset.txt', 'w').write(''.join(sorted(chars)))
PY

# 2) 三档字号，4bpp 抗锯齿，含 ASCII
CJK=$(cat /tmp/cjk_charset.txt)
for size in 20 28 48; do
  npx --yes lv_font_conv \
    --font "/System/Library/Fonts/Supplemental/Arial Unicode.ttf" \
    --size $size --bpp 4 --format lvgl --range 0x20-0x7E --symbols "$CJK" \
    --lv-include lvgl.h -o components/app_display/fonts/ui_font_${size}.c
done
```

字号分工：20 = 正文/角标/页码，28 = 副标题/键位，48 = 状态大字/百分比。

## 换成产品字体时

只需要换 `--font` 指向的 .ttf 并重跑，代码里 `ui_font_20/28/48` 三个符号不变 ——
布局没有硬编码任何字体路径。
