#!/usr/bin/env python3
"""ansi2svg: turn a terminal screen with SGR colours into an SVG screenshot.

    tmux capture-pane -e -p -t SESSION | tools/ansi2svg.py > shot.svg

The screen is drawn cell by cell on a fixed grid (each run of text is
stretched to its exact width), so frames and box-drawing characters line up
whatever monospace font the viewer has.
"""
import re
import sys
import unicodedata
from html import escape

CW, LH, FS, PAD = 8.4, 18, 14, 14
DEF_FG, DEF_BG = "#d6dde4", "#000000"
BASE16 = ["#000000", "#cd3131", "#0dbc79", "#e5e510", "#2472c8", "#bc3fbc", "#11a8cd", "#e5e5e5",
          "#666666", "#f14c4c", "#23d18b", "#f5f543", "#3b8eea", "#d670d6", "#29b8db", "#ffffff"]


def idx256(n):
    if n < 16:
        return BASE16[n]
    if n < 232:
        n -= 16
        lv = [0, 95, 135, 175, 215, 255]
        return "#%02x%02x%02x" % (lv[n // 36], lv[(n // 6) % 6], lv[n % 6])
    g = 8 + (n - 232) * 10
    return "#%02x%02x%02x" % (g, g, g)


def width(ch):
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


def parse(lines):
    """rows of cells: (char, fg, bg, bold, italic, underline)"""
    st = dict(fg=None, bg=None, b=False, i=False, u=False, rev=False)
    rows = []
    sgr = re.compile(r"\x1b\[([0-9;:]*)m")
    for line in lines:
        cells = []
        pos = 0
        for m in list(sgr.finditer(line)) + [None]:
            text = line[pos:m.start()] if m else line[pos:]
            for ch in text:
                if ch in "\r\n":
                    continue
                fg, bg = st["fg"], st["bg"]
                if st["rev"]:
                    fg, bg = bg or DEF_BG, fg or DEF_FG
                cells.append((ch, fg, bg, st["b"], st["i"], st["u"]))
                if width(ch) == 2:
                    cells.append(("", fg, bg, st["b"], st["i"], st["u"]))
            if not m:
                break
            pos = m.end()
            ps = [p for p in re.split("[;:]", m.group(1))] or ["0"]
            k = 0
            while k < len(ps):
                p = int(ps[k]) if ps[k] else 0
                if p == 0:
                    st.update(fg=None, bg=None, b=False, i=False, u=False, rev=False)
                elif p == 1:
                    st["b"] = True
                elif p == 3:
                    st["i"] = True
                elif p == 4:
                    st["u"] = True
                elif p == 7:
                    st["rev"] = True
                elif p in (22,):
                    st["b"] = False
                elif p == 23:
                    st["i"] = False
                elif p == 24:
                    st["u"] = False
                elif p == 27:
                    st["rev"] = False
                elif 30 <= p <= 37:
                    st["fg"] = BASE16[p - 30]
                elif 90 <= p <= 97:
                    st["fg"] = BASE16[p - 90 + 8]
                elif 40 <= p <= 47:
                    st["bg"] = BASE16[p - 40]
                elif 100 <= p <= 107:
                    st["bg"] = BASE16[p - 100 + 8]
                elif p == 39:
                    st["fg"] = None
                elif p == 49:
                    st["bg"] = None
                elif p in (38, 48):
                    key = "fg" if p == 38 else "bg"
                    mode = int(ps[k + 1]) if k + 1 < len(ps) and ps[k + 1] else 0
                    if mode == 2:
                        vals = [x for x in ps[k + 2:k + 6] if x != ""][:3]
                        r, g, b = (int(v) for v in vals)
                        st[key] = "#%02x%02x%02x" % (r, g, b)
                        k += 4
                    elif mode == 5:
                        st[key] = idx256(int(ps[k + 2]))
                        k += 2
                k += 1
        rows.append(cells)
    return rows


def render(rows, title=None):
    ncols = max((len(r) for r in rows), default=80)
    nrows = len(rows)
    top = PAD + (24 if title else 0)
    w = ncols * CW + 2 * PAD
    h = nrows * LH + top + PAD
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{w:.0f}" height="{h:.0f}" '
           f'viewBox="0 0 {w:.0f} {h:.0f}" font-family="DejaVu Sans Mono, Menlo, Consolas, monospace" '
           f'font-size="{FS}">',
           f'<rect width="100%" height="100%" rx="8" fill="#0b0d10"/>',
           f'<rect x="{PAD - 4}" y="{top - 4}" width="{ncols * CW + 8:.1f}" height="{nrows * LH + 8}" '
           f'fill="{DEF_BG}"/>']
    if title:
        out.append(f'<text x="{PAD}" y="{PAD + 10}" fill="#7a8590" font-size="12">{escape(title)}</text>')
    for y, row in enumerate(rows):
        base = top + y * LH
        # backgrounds
        x = 0
        while x < len(row):
            bg = row[x][2]
            x2 = x
            while x2 < len(row) and row[x2][2] == bg:
                x2 += 1
            if bg and bg != DEF_BG:
                out.append(f'<rect x="{PAD + x * CW:.1f}" y="{base}" width="{(x2 - x) * CW + 0.6:.1f}" '
                           f'height="{LH + 0.6}" fill="{bg}"/>')
            x = x2
        # text runs
        x = 0
        while x < len(row):
            ch, fg, bg, b, it, u = row[x]
            x2 = x
            txt = ""
            while x2 < len(row) and row[x2][1:] == row[x][1:]:
                txt += row[x2][0]
                x2 += 1
            # frame lines as real lines, so they join without gaps
            if txt and set(txt) <= set("\u2502\u2500"):
                col = fg or DEF_FG
                for k, c in enumerate(txt):
                    cx = PAD + (x + k) * CW
                    if c == "\u2502":
                        out.append(f'<line x1="{cx + CW / 2:.1f}" y1="{base}" x2="{cx + CW / 2:.1f}" '
                                   f'y2="{base + LH}" stroke="{col}" stroke-width="1"/>')
                    else:
                        out.append(f'<line x1="{cx:.1f}" y1="{base + LH / 2:.1f}" x2="{cx + CW:.1f}" '
                                   f'y2="{base + LH / 2:.1f}" stroke="{col}" stroke-width="1"/>')
                x = x2
                continue
            if txt.strip():
                attrs = f'fill="{fg or DEF_FG}"'
                if b:
                    attrs += ' font-weight="bold"'
                if it:
                    attrs += ' font-style="italic"'
                if u:
                    attrs += ' text-decoration="underline"'
                out.append(f'<text x="{PAD + x * CW:.1f}" y="{base + LH - 5}" {attrs} xml:space="preserve" '
                           f'textLength="{(x2 - x) * CW:.1f}" lengthAdjust="spacingAndGlyphs">{escape(txt)}</text>')
            x = x2
    out.append("</svg>")
    return "\n".join(out)


if __name__ == "__main__":
    title = sys.argv[1] if len(sys.argv) > 1 else None
    data = sys.stdin.read().split("\n")
    while data and not data[-1].strip():
        data.pop()
    sys.stdout.write(render(parse(data), title))
