#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates the wallpapers and the splash image of tuxling as PNG (Chromium headless).

Usage: erzeuge.py [--nacht] <rubik700.woff2> [motif ...]
Font: Rubik Bold (SIL OFL) as woff2. The PNGs are written to the current directory; the package carries them
as JPEG (quality 92, 4:4:4): wallpapers glas_kolonie, kubismus_kolonie, kubismus, glasfenster, splash image bootbild.
--nacht makes the version for dark colour schemes (<motif>-nacht-<W>x<H>.png, in the package below contents/images_dark):
moon instead of sun, all tones muted so that white text stays readable on them.
"""
import base64
import os
import random
import subprocess
import sys
import tempfile

C = dict(night0="#0B0E14", night1="#171C2C", coal="#2B313A", snow="#DDE6EE",
         ice="#9CC9E0", teal="#2FB8A8", violet="#6B4FD8", rose="#D6456B",
         ember="#E8833A", amber="#F2B33D")

GROESSEN = [(1440, 3200), (3840, 2160)]
NACHT = False
# Night version: saturation S, then the tone curve output = A * input^E (per channel, sRGB, blue a little cooler); white
# lands at about A
NACHT_S, NACHT_A, NACHT_E = 1.35, 0.55, 1.3
SONNE = [C['amber'], "#F6C85F", C['ember'], "#F4D27A", "#EFA24A"]
MOND = ["#DDE6EE", "#C9D6E2", "#9CC9E0", "#B7C4D4", "#E6ECF2"]


def logo(x, y, size):
    """Logo (viewBox 120) with its upper left corner at x,y and edge length size."""
    s = size / 120
    return f'''<g transform="translate({x:.1f} {y:.1f}) scale({s:.4f})">
<rect x="34" y="104" width="18" height="8" rx="4" fill="{C['ember']}"/><rect x="68" y="104" width="18" height="8" rx="4" fill="{C['ember']}"/>
<rect x="28" y="8" width="64" height="100" rx="18" fill="{C['coal']}"/>
<rect x="52" y="15" width="16" height="4" rx="2" fill="#0F1216"/>
<path d="M38 48 C38 32 52 28 60 40 C68 28 82 32 82 48 L82 88 Q82 98 72 98 L48 98 Q38 98 38 88 Z" fill="{C['snow']}"/>
<circle cx="51" cy="45" r="3.2" fill="#0F1216"/><circle cx="69" cy="45" r="3.2" fill="#0F1216"/>
<path d="M53 53 L67 53 L60 62 Z" fill="{C['ember']}"/></g>'''


def maske(cx, cy, w):
    """Face shape of the logo (double arc on top, straight sides), centred on cx,cy."""
    s = w / 44
    T = cy - 15 * s
    B = T + 50 * s
    l, r = cx - w / 2, cx + w / 2
    return (f"M{l:.1f} {T:.1f} C{l:.1f} {T-16*s:.1f} {cx-8*s:.1f} {T-20*s:.1f} {cx:.1f} {T-8*s:.1f} "
            f"C{cx+8*s:.1f} {T-20*s:.1f} {r:.1f} {T-16*s:.1f} {r:.1f} {T:.1f} "
            f"L{r:.1f} {B-10*s:.1f} Q{r:.1f} {B:.1f} {r-10*s:.1f} {B:.1f} "
            f"L{l+10*s:.1f} {B:.1f} Q{l:.1f} {B:.1f} {l:.1f} {B-10*s:.1f} Z")


def bogen(cx, cy, w, h):
    """Offener Doppelbogen von (cx-w/2, cy) nach (cx+w/2, cy)."""
    l, r = cx - w / 2, cx + w / 2
    return (f"M{l:.1f} {cy:.1f} C{l:.1f} {cy-h:.1f} {cx-w*.18:.1f} {cy-h*1.2:.1f} {cx:.1f} {cy-h*.45:.1f} "
            f"C{cx+w*.18:.1f} {cy-h*1.2:.1f} {r:.1f} {cy-h:.1f} {r:.1f} {cy:.1f}")


def mix(a, b, t):
    a = [int(a[i:i+2], 16) for i in (1, 3, 5)]
    b = [int(b[i:i+2], 16) for i in (1, 3, 5)]
    return "#" + "".join(f"{round(x + (y - x) * t):02X}" for x, y in zip(a, b))


def verlauf(stops, t):
    t = min(max(t, 0), 1) * (len(stops) - 1)
    i = min(int(t), len(stops) - 2)
    return mix(stops[i], stops[i + 1], t - i)


def koerner(W, H):
    return f'''<filter id="grain" x="0" y="0" width="100%" height="100%"><feTurbulence type="fractalNoise" baseFrequency="0.85" numOctaves="2" stitchTiles="stitch"/>
<feColorMatrix values="0 0 0 0 1 0 0 0 0 1 0 0 0 0 1 0.14 0 0 0 -0.05"/></filter>'''


def grund(W, H, oben, unten):
    return f'''<linearGradient id="bg" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{oben}"/><stop offset="1" stop-color="{unten}"/></linearGradient>'''


def polarlicht(W, H):
    m = min(W, H)
    hoch = H > W
    defs = grund(W, H, C['night0'], C['night1']) + koerner(W, H)
    defs += f'<filter id="blur" x="-50%" y="-50%" width="200%" height="200%"><feGaussianBlur stdDeviation="{m*0.07:.0f}"/></filter>'
    defs += f'<linearGradient id="g1" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="{W}" y2="0"><stop offset="0" stop-color="{C["teal"]}"/><stop offset="1" stop-color="{C["violet"]}"/></linearGradient>'
    defs += f'<linearGradient id="g2" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="{W}" y2="0"><stop offset="0" stop-color="{C["violet"]}"/><stop offset="1" stop-color="{C["rose"]}"/></linearGradient>'
    cy1 = H * (0.60 if hoch else 0.70)
    bw = W * (1.5 if hoch else 1.15)
    bh = H * (0.26 if hoch else 0.42)
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/>'
    body += f'<g filter="url(#blur)" fill="none" stroke-linecap="round">'
    body += f'<path d="{bogen(W*.5, cy1, bw, bh)}" stroke="url(#g1)" stroke-width="{m*0.2:.0f}" opacity=".9"/>'
    body += f'<path d="{bogen(W*.45, cy1 + H*0.16, bw*1.1, bh*0.8)}" stroke="url(#g2)" stroke-width="{m*0.17:.0f}" opacity=".85"/>'
    body += f'<ellipse cx="{W*.62:.0f}" cy="{H*1.02:.0f}" rx="{W*.55:.0f}" ry="{H*.16:.0f}" fill="{C["ember"]}" opacity=".85"/>'
    body += '</g><g fill="none">'
    for k in range(9):
        y = cy1 - H * 0.05 + k * H * 0.035
        body += f'<path d="{bogen(W*.5, y, bw*0.9, bh*0.85)}" stroke="{C["snow"]}" stroke-width="{m*0.0016:.1f}" opacity="{0.22 - k*0.02:.2f}"/>'
    body += '</g>'
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def kolonie(W, H):
    rnd = random.Random(7)
    m = min(W, H)
    hoch = H > W
    defs = grund(W, H, C['night0'], C['night1']) + koerner(W, H)
    defs += f'<filter id="blur" x="-50%" y="-50%" width="200%" height="200%"><feGaussianBlur stdDeviation="{m*0.09:.0f}"/></filter>'
    farben = [C['teal'], C['violet'], C['rose'], C['ember'], C['amber'], C['ice']]
    for i, f in enumerate(farben):
        defs += f'<linearGradient id="p{i}" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{f}"/><stop offset="1" stop-color="{C["night0"]}" stop-opacity=".2"/></linearGradient>'
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/>'
    body += f'<g filter="url(#blur)"><ellipse cx="{W*.3:.0f}" cy="{H*(.62 if hoch else .55):.0f}" rx="{W*.45:.0f}" ry="{H*.12:.0f}" fill="{C["violet"]}" opacity=".55"/>'
    body += f'<ellipse cx="{W*.72:.0f}" cy="{H*(.68 if hoch else .62):.0f}" rx="{W*.4:.0f}" ry="{H*.1:.0f}" fill="{C["ember"]}" opacity=".45"/></g>'
    basis = H * (0.62 if hoch else 0.5)
    for reihe, (dichte, hmin, hmax, op) in enumerate([(0.07, .14, .30, .35), (0.095, .10, .24, .95)]):
        pw = m * dichte
        n = int(W / (pw * 1.35)) + 2
        versatz = rnd.uniform(-pw, 0)
        stimme = rnd.sample(range(1, n - 1), 3) if reihe == 1 else []
        for i in range(n):
            x = versatz + i * pw * 1.35
            h = H * rnd.uniform(hmin, hmax) * (1 if hoch else 1.5)
            y = basis + reihe * H * 0.07 + rnd.uniform(0, H * 0.06) - h * 0.3
            fi = rnd.randrange(len(farben))
            body += f'<rect x="{x:.1f}" y="{y:.1f}" width="{pw:.1f}" height="{H:.1f}" rx="{pw/2:.1f}" fill="url(#p{fi})" opacity="{op}"/>'
            if i in stimme:
                mw = pw * 0.62
                body += f'<path d="{maske(x + pw/2, y + pw*0.95, mw)}" fill="{C["snow"]}" opacity=".92"/>'
                s = mw / 44
                bx, by = x + pw / 2, y + pw * 0.95 - 10 * s
                body += f'<path d="M{bx-7*s:.1f} {by+13*s:.1f} L{bx+7*s:.1f} {by+13*s:.1f} L{bx:.1f} {by+22*s:.1f} Z" fill="{C["ember"]}"/>'
                body += f'<circle cx="{bx-9*s:.1f}" cy="{by+5*s:.1f}" r="{3.2*s:.1f}" fill="{C["night0"]}"/><circle cx="{bx+9*s:.1f}" cy="{by+5*s:.1f}" r="{3.2*s:.1f}" fill="{C["night0"]}"/>'
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def glut(W, H):
    m = min(W, H)
    hoch = H > W
    defs = grund(W, H, "#0D0B14", C['night0']) + koerner(W, H)
    paare = [(C['violet'], C['teal']), (C['rose'], C['ember']), (C['teal'], C['ice']),
             (C['ember'], C['amber']), (C['violet'], C['rose'])]
    for i, (a, b) in enumerate(paare):
        defs += f'<linearGradient id="k{i}" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="{a}"/><stop offset="1" stop-color="{b}"/></linearGradient>'
    defs += f'<filter id="weich"><feGaussianBlur stdDeviation="{m*0.012:.0f}"/></filter>'
    w0, h0 = m * 0.62, m * 1.0
    cx, cy = W * 0.5, H * (0.55 if hoch else 0.5)
    lagen = [(-34, -.55, -.30, 1.15, 0, True), (22, .50, -.18, 1.05, 1, True),
             (-8, -.12, .10, 1.0, 2, False), (30, .30, .30, .85, 3, False), (-20, -.38, .38, .7, 4, False)]
    if hoch:
        # centres as fractions of width and height
        lagen = [(-30, .12, .20, 1.0, 0, True), (24, .88, .34, .95, 1, True),
                 (-10, .45, .50, 1.0, 2, False), (28, .78, .70, .85, 3, False), (-18, .22, .84, .8, 4, False)]
        pos = lambda dx, dy: (dx * W, dy * H)
    else:
        lagen = [(a, dx * 1.6, dy * .9, sc, i, bl) for a, dx, dy, sc, i, bl in lagen]
        pos = lambda dx, dy: (cx + dx * m, cy + dy * m)
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/><g>'
    for ang, dx, dy, sc, i, bl in lagen:
        w, h = w0 * sc, h0 * sc
        px, py = pos(dx, dy)
        x, y = px - w / 2, py - h / 2
        f = ' filter="url(#weich)"' if bl else ''
        body += (f'<rect x="{x:.0f}" y="{y:.0f}" width="{w:.0f}" height="{h:.0f}" rx="{w*0.28:.0f}" fill="url(#k{i})" '
                 f'opacity=".78" style="mix-blend-mode:screen" transform="rotate({ang} {x+w/2:.0f} {y+h/2:.0f})"{f}/>')
    body += '</g>'
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def konturen(W, H):
    m = min(W, H)
    hoch = H > W
    defs = grund(W, H, C['night0'], "#121726") + koerner(W, H)
    defs += f'<filter id="blur" x="-50%" y="-50%" width="200%" height="200%"><feGaussianBlur stdDeviation="{m*0.08:.0f}"/></filter>'
    cx, cy = W * 0.5, H * (0.56 if hoch else 0.52)
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/>'
    body += f'<circle cx="{cx:.0f}" cy="{cy:.0f}" r="{m*0.32:.0f}" fill="{C["violet"]}" opacity=".35" filter="url(#blur)"/>'
    stops = [C['amber'], C['ember'], C['rose'], C['violet'], C['teal'], C['ice']]
    n = 30
    body += '<g fill="none" stroke-linejoin="round">'
    for k in range(n):
        t = k / (n - 1)
        w = m * (0.10 + k * 0.085)
        body += (f'<path d="{maske(cx, cy, w)}" stroke="{verlauf(stops, t)}" '
                 f'stroke-width="{m*(0.006 - t*0.003):.1f}" opacity="{1 - t*0.55:.2f}"/>')
    body += '</g>'
    s = m * 0.10 / 44
    body += f'<path d="M{cx-7*s:.1f} {cy-4*s:.1f} L{cx+7*s:.1f} {cy-4*s:.1f} L{cx:.1f} {cy+5*s:.1f} Z" fill="{C["ember"]}"/>'
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def bootbild(W, H):
    m = min(W, H)
    defs = grund(W, H, C['night0'], C['night0']) + koerner(W, H)
    defs += f'<filter id="blur" x="-50%" y="-50%" width="200%" height="200%"><feGaussianBlur stdDeviation="{m*0.09:.0f}"/></filter>'
    L = m * 0.34
    cx, cy = W / 2, H * 0.46
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/><g filter="url(#blur)">'
    body += f'<circle cx="{cx - L*.45:.0f}" cy="{cy - L*.25:.0f}" r="{L*.5:.0f}" fill="{C["teal"]}" opacity=".55"/>'
    body += f'<circle cx="{cx + L*.4:.0f}" cy="{cy - L*.1:.0f}" r="{L*.5:.0f}" fill="{C["violet"]}" opacity=".6"/>'
    body += f'<circle cx="{cx + L*.1:.0f}" cy="{cy + L*.45:.0f}" r="{L*.45:.0f}" fill="{C["ember"]}" opacity=".5"/></g>'
    body += logo(cx - L / 2, cy - L / 2, L)
    body += (f'<text x="{cx:.0f}" y="{cy + L*0.5 + m*0.13:.0f}" text-anchor="middle" font-family="Rubik" font-weight="700" '
             f'font-size="{m*0.075:.0f}" fill="{C["snow"]}" letter-spacing="{-m*0.0008:.1f}">tuxling</text>')
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


DUNKEL = "#15171C"
KOERPER = "M46 8 L74 8 Q92 8 92 26 L92 90 Q92 108 74 108 L46 108 Q28 108 28 90 L28 26 Q28 8 46 8 Z"
GESICHT = "M38 48 C38 32 52 28 60 40 C68 28 82 32 82 48 L82 88 Q82 98 72 98 L48 98 Q38 98 38 88 Z"


def clip(poly, a, b, c):
    """Clip a convex polygon to the half plane a*x + b*y <= c."""
    out = []
    n = len(poly)
    for i in range(n):
        P, Q = poly[i], poly[(i + 1) % n]
        fp = a * P[0] + b * P[1] - c
        fq = a * Q[0] + b * Q[1] - c
        if fp <= 0:
            out.append(P)
        if fp * fq < 0:
            t = fp / (fp - fq)
            out.append((P[0] + t * (Q[0] - P[0]), P[1] + t * (Q[1] - P[1])))
    return out


def flaeche(poly):
    return abs(sum(poly[i][0] * poly[(i + 1) % len(poly)][1] - poly[(i + 1) % len(poly)][0] * poly[i][1]
                   for i in range(len(poly)))) / 2


def pfad(poly):
    return "M" + " L".join(f"{x:.1f} {y:.1f}" for x, y in poly) + " Z"


def voronoi(pts, x0, y0, x1, y1):
    zellen = []
    for p in pts:
        poly = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
        for q in sorted(pts, key=lambda q: (q[0] - p[0]) ** 2 + (q[1] - p[1]) ** 2)[1:40]:
            a, b = q[0] - p[0], q[1] - p[1]
            c = (q[0] ** 2 + q[1] ** 2 - p[0] ** 2 - p[1] ** 2) / 2
            poly = clip(poly, a, b, c)
            if not poly:
                break
        if len(poly) >= 3:
            zellen.append((p, poly))
    return zellen


def glatt(pts):
    """Geschlossener Catmull-Rom-Pfad durch pts."""
    n = len(pts)
    d = f"M{pts[0][0]:.1f} {pts[0][1]:.1f}"
    for i in range(n):
        p0, p1, p2, p3 = pts[i - 1], pts[i], pts[(i + 1) % n], pts[(i + 2) % n]
        c1 = (p1[0] + (p2[0] - p0[0]) / 6, p1[1] + (p2[1] - p0[1]) / 6)
        c2 = (p2[0] - (p3[0] - p1[0]) / 6, p2[1] - (p3[1] - p1[1]) / 6)
        d += f" C{c1[0]:.1f} {c1[1]:.1f} {c2[0]:.1f} {c2[1]:.1f} {p2[0]:.1f} {p2[1]:.1f}"
    return d + " Z"


def schraffur(m):
    return (f'<pattern id="schraffur" width="{m*0.012:.0f}" height="{m*0.012:.0f}" patternUnits="userSpaceOnUse" '
            f'patternTransform="rotate(35)"><line x1="0" y1="0" x2="0" y2="{m*0.012:.0f}" stroke="{DUNKEL}" '
            f'stroke-width="{m*0.003:.1f}" opacity=".45"/></pattern>')


def bruchflaechen(rnd, W, H, linien, abdunkeln=(0.2, 0.55)):
    """Cut an area into convex shards with random straight lines."""
    import math
    m = min(W, H)
    tafel = ["#C8963E", "#B5553C", "#24407A", "#2FB8A8", "#6B4FD8", "#D6456B", "#E9D8B4", "#3A4250", "#E8833A", "#1E2A44"]
    polys = [[(0, 0), (W, 0), (W, H), (0, H)]]
    for _ in range(linien):
        px, py = rnd.uniform(0, W), rnd.uniform(0, H)
        ang = rnd.uniform(0, math.pi)
        a, b = math.sin(ang), -math.cos(ang)
        c = a * px + b * py
        neu = []
        for p in polys:
            l, r = clip(p, a, b, c), clip(p, -a, -b, -c)
            if len(l) >= 3 and len(r) >= 3 and min(flaeche(l), flaeche(r)) > (m * 0.05) ** 2:
                neu += [l, r]
            else:
                neu.append(p)
        polys = neu
    body = ""
    for p in polys:
        f = mix(rnd.choice(tafel), C['night0'], rnd.uniform(*abdunkeln))
        body += f'<path d="{pfad(p)}" fill="{f}" stroke="{DUNKEL}" stroke-width="{m*0.005:.1f}" stroke-linejoin="round"/>'
        if rnd.random() < 0.3:
            body += f'<path d="{pfad(p)}" fill="url(#schraffur)"/>'
    return body


KUB_FARBEN = [
    dict(l="#24407A", r="#4B3A8F", r2="#6B4FD8", mr="#E9D8B4", ms="#D6456B", fl="#2FB8A8", f1="#E8833A", f2="#F2B33D", b2="#F2B33D"),
    dict(l="#1F5C5A", r="#2FB8A8", r2="#9CC9E0", mr="#F2B33D", ms="#6B4FD8", fl="#D6456B", f1="#E8833A", f2="#E9D8B4", b2="#E8833A"),
    dict(l="#5A2340", r="#D6456B", r2="#E8833A", mr="#9CC9E0", ms="#24407A", fl="#F2B33D", f1="#F2B33D", f2="#E8833A", b2="#F2B33D"),
    dict(l="#3A4250", r="#6B4FD8", r2="#D6456B", mr="#DDE6EE", ms="#2FB8A8", fl="#E8833A", f1="#E8833A", f2="#D6456B", b2="#E8833A"),
    dict(l="#7A3B1E", r="#E8833A", r2="#F2B33D", mr="#E9D8B4", ms="#1F5C5A", fl="#6B4FD8", f1="#2FB8A8", f2="#F2B33D", b2="#D6456B"),
]


def kub_pinguin(x, y, S, f, spiegel=False, dreh=0.0):
    """Kubistischer Pinguin, Mittelpunkt x,y, Groesse S."""
    s = S / 120
    st = f'stroke="{DUNKEL}" stroke-width="2.2" stroke-linejoin="round"'
    return f'''<g transform="translate({x:.1f} {y:.1f}) rotate({dreh:.1f}) scale({-s if spiegel else s:.4f} {s:.4f}) translate(-60 -57)">
<path d="M30 58 L12 86 L30 84 Z" fill="{f['fl']}" {st}/>
<rect x="32" y="106" width="20" height="8" rx="4" fill="{f['f1']}" {st}/><rect x="70" y="100" width="20" height="8" rx="4" fill="{f['f2']}" {st}/>
<path d="M60 8 L46 8 Q28 8 28 26 L28 90 Q28 108 46 108 L60 108 Z" fill="{f['l']}" {st}/>
<path d="M63 0 L75 0 Q95 0 95 20 L95 82 Q95 102 77 102 L63 102 Z" fill="{f['r']}" {st}/>
<path d="M63 62 L95 40 L95 82 Q95 102 77 102 L63 102 Z" fill="{f['r2']}" {st}/>
<path d="M28 26 Q28 8 46 8 L60 8 L60 30 Z" fill="url(#schraffur)"/>
<rect x="49" y="14" width="14" height="4" rx="2" fill="{DUNKEL}"/>
<path d="M38 50 C38 34 52 30 60 42 L60 98 L48 98 Q38 98 38 88 Z" fill="#DDE6EE" {st}/>
<path d="M38 72 L60 62 L60 98 L48 98 Q38 98 38 88 Z" fill="#B9C8D6" {st}/>
<path d="M63 34 L81 28 L87 50 L85 90 L63 92 Z" fill="{f['mr']}" {st}/>
<path d="M63 70 L85 64 L85 90 L63 92 Z" fill="{f['ms']}" opacity=".55"/>
<circle cx="49" cy="48" r="6" fill="#fff" {st}/><circle cx="50" cy="48" r="3" fill="{DUNKEL}"/>
<path d="M68 42 Q75 35 82 42 Q75 47 68 42 Z" fill="#fff" {st}/><circle cx="75.5" cy="41.5" r="2.4" fill="{DUNKEL}"/>
<path d="M51 58 L60 58 L57 67 Z" fill="#E8833A" {st}/>
<path d="M85 50 L106 56 L85 62 Z" fill="{f['b2']}" {st}/>
</g>'''


def kubismus(W, H):
    rnd = random.Random(11)
    m = min(W, H)
    hoch = H > W
    defs = koerner(W, H) + schraffur(m)
    body = bruchflaechen(rnd, W, H, 18)
    S = (W * 0.78) if hoch else (H * 0.8)
    cx, cy = W / 2, H * (0.5 if hoch else 0.52)
    body += (f'<circle cx="{cx + S*0.2:.0f}" cy="{cy - S*0.22:.0f}" r="{S*0.3:.0f}" fill="{mix(C["amber"], C["night0"], .2)}" '
             f'stroke="{DUNKEL}" stroke-width="{m*0.005:.1f}"/>')
    body += kub_pinguin(cx, cy + S * 0.03, S, KUB_FARBEN[0])
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/><rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def kolonie_reihen(rnd, W, H):
    """Pinguinpositionen (x, y, groesse, dreh, spiegel), von hinten nach vorn."""
    if H > W:
        reihen = [(0.27, 0.36 * W, 4), (0.39, 0.46 * W, 4), (0.53, 0.58 * W, 3), (0.69, 0.72 * W, 3), (0.87, 0.88 * W, 2), (1.0, 1.0 * W, 2)]
    else:
        reihen = [(0.26, 0.28 * H, 10), (0.44, 0.38 * H, 8), (0.64, 0.5 * H, 7), (0.88, 0.64 * H, 6)]
    out = []
    for yf, S, n in reihen:
        abstand = W / n
        start = rnd.uniform(0.2, 0.8) * abstand
        for i in range(n):
            x = start + i * abstand + rnd.uniform(-0.22, 0.22) * abstand
            y = H * yf + rnd.uniform(-0.04, 0.04) * S
            out.append((x, y, S * rnd.uniform(0.85, 1.15), rnd.uniform(-11, 11), rnd.random() < 0.5))
    return out


def kubismus_kolonie(W, H):
    rnd = random.Random(31)
    m = min(W, H)
    hoch = H > W
    defs = koerner(W, H) + schraffur(m)
    body = bruchflaechen(rnd, W, H, 26)
    sx, sy, sr = W * 0.7, H * (0.12 if hoch else 0.2), m * (0.26 if hoch else 0.2)
    hell, halb = (C["snow"], C["ice"]) if NACHT else (C["amber"], C["ember"])
    body += (f'<circle cx="{sx:.0f}" cy="{sy:.0f}" r="{sr:.0f}" fill="{mix(hell, C["night0"], .15)}" '
             f'stroke="{DUNKEL}" stroke-width="{m*0.005:.1f}"/>'
             f'<path d="M{sx:.0f} {sy-sr:.0f} A{sr:.0f} {sr:.0f} 0 0 1 {sx:.0f} {sy+sr:.0f} Z" fill="{mix(halb, C["night0"], .1)}" '
             f'stroke="{DUNKEL}" stroke-width="{m*0.005:.1f}"/>')
    # a penguin dives through the picture head first
    body += kub_pinguin(W * 0.24, H * (0.1 if hoch else 0.14), m * (0.22 if hoch else 0.2), KUB_FARBEN[2], False, 160)
    for x, y, S, dreh, spiegel in kolonie_reihen(rnd, W, H):
        body += kub_pinguin(x, y, S, rnd.choice(KUB_FARBEN), spiegel, dreh)
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/><rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


GLAS_KOERPER = [["#2B313A", "#323A47", "#24407A", "#1E2A44", "#3A4250", "#2A2F55"],
                ["#1F3F4A", "#1F5C5A", "#26474F", "#2B3A40", "#18484A"],
                ["#3A1F3F", "#4B2A55", "#5A2340", "#3B2A5A", "#462A48"],
                ["#2A2F55", "#3B2A7A", "#24407A", "#33306A", "#1E2A44"]]
GLAS_GESICHT = [["#DDE6EE", "#CFDDE8", "#E9EEF3", "#BFD3E2", "#F4F6F8", "#D4E4EF"],
                ["#F6E3B8", "#F2D49A", "#FBEBC8", "#EED9A8", "#F8E6C2"],
                ["#F4D3DC", "#EBC0CC", "#F8E1E7", "#E6B6C4", "#F2CCD6"],
                ["#CFEAEA", "#B8DEDD", "#DDF1F0", "#C4E4E6", "#E6F5F4"]]


def glas_pinguin(rnd, x, y, S, dreh, koerper, gesicht, blei, lw_px, nk=46, ng=24):
    """Penguin made of glass pieces, centre x,y; needs the clipPaths ck and cg."""
    s = S / 120
    lw = lw_px / s
    g = f'<g transform="translate({x:.1f} {y:.1f}) rotate({dreh:.1f}) scale({s:.4f}) translate(-60 -60)" stroke="{blei}" stroke-linejoin="round">'
    g += f'<rect x="34" y="102" width="18" height="12" rx="5" fill="{C["ember"]}" stroke-width="{lw:.2f}"/><rect x="68" y="102" width="18" height="12" rx="5" fill="{C["ember"]}" stroke-width="{lw:.2f}"/>'
    g += '<g clip-path="url(#ck)">'
    for _, poly in voronoi([(rnd.uniform(28, 92), rnd.uniform(8, 108)) for _ in range(nk)], 28, 8, 92, 108):
        g += f'<path d="{pfad(poly)}" fill="{rnd.choice(koerper)}" stroke-width="{lw:.2f}"/>'
    g += f'</g><path d="{KOERPER}" fill="none" stroke-width="{lw*1.8:.2f}"/>'
    g += '<g clip-path="url(#cg)">'
    for _, poly in voronoi([(rnd.uniform(38, 82), rnd.uniform(28, 98)) for _ in range(ng)], 38, 28, 82, 98):
        g += f'<path d="{pfad(poly)}" fill="{rnd.choice(gesicht)}" stroke-width="{lw:.2f}"/>'
    g += f'</g><path d="{GESICHT}" fill="none" stroke-width="{lw*1.8:.2f}"/>'
    g += f'<rect x="51" y="14" width="18" height="5" rx="2.5" fill="{blei}" stroke="none"/>'
    g += f'<circle cx="51" cy="45" r="4" fill="#0F1216" stroke-width="{lw:.2f}"/><circle cx="69" cy="45" r="4" fill="#0F1216" stroke-width="{lw:.2f}"/>'
    g += f'<path d="M52 53 L68 53 L60 63 Z" fill="{C["ember"]}" stroke-width="{lw:.2f}"/></g>'
    return g


def glas_defs():
    return (f'<clipPath id="ck"><path d="{KOERPER}"/></clipPath><clipPath id="cg"><path d="{GESICHT}"/></clipPath>'
            f'<radialGradient id="licht" cx=".5" cy="0" r="1"><stop offset="0" stop-color="#fff" stop-opacity=".16"/>'
            f'<stop offset=".7" stop-color="#fff" stop-opacity="0"/></radialGradient>')


def glas_grund(rnd, W, H, stops, dichte, blei):
    m = min(W, H)
    pts = [(rnd.uniform(0, W), rnd.uniform(0, H)) for _ in range(int(W * H / (m * dichte) ** 2))]
    body = ""
    for (x, y), poly in voronoi(pts, 0, 0, W, H):
        t = (x / W) * 0.45 + (y / H) * 0.55 + rnd.uniform(-0.12, 0.12)
        f = mix(verlauf(stops, t), C['night0'], rnd.uniform(0.15, 0.5))
        body += f'<path d="{pfad(poly)}" fill="{f}" stroke="{blei}" stroke-width="{m*0.006:.1f}" stroke-linejoin="round"/>'
    return body


def glasfenster(W, H):
    rnd = random.Random(5)
    m = min(W, H)
    hoch = H > W
    blei = "#0A0C10"
    defs = koerner(W, H) + glas_defs()
    body = glas_grund(rnd, W, H, [C['teal'], C['violet'], C['rose'], C['ember'], C['amber']], 0.11, blei)
    S = (W * 0.72) if hoch else (H * 0.78)
    body += glas_pinguin(rnd, W / 2, H * (0.5 if hoch else 0.52), S, 0, GLAS_KOERPER[0], GLAS_GESICHT[0], blei, m * 0.006)
    body += f'<rect width="{W}" height="{H}" fill="url(#licht)"/><rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def glas_kolonie(W, H):
    rnd = random.Random(17)
    m = min(W, H)
    hoch = H > W
    blei = "#0A0C10"
    defs = koerner(W, H) + glas_defs()
    body = glas_grund(rnd, W, H, ["#3B2A7A", C['violet'], C['teal'], C['rose'], C['ember']], 0.1, blei)
    sx, sy, sr = W * 0.68, H * (0.13 if hoch else 0.2), m * (0.25 if hoch else 0.19)
    defs += f'<clipPath id="sonne"><circle cx="{sx:.0f}" cy="{sy:.0f}" r="{sr:.0f}"/></clipPath>'
    sp = [(sx + rnd.uniform(-sr, sr), sy + rnd.uniform(-sr, sr)) for _ in range(30)]
    body += '<g clip-path="url(#sonne)">'
    for (x, y), poly in voronoi(sp, sx - sr, sy - sr, sx + sr, sy + sr):
        f = rnd.choice(MOND if NACHT else SONNE)
        body += f'<path d="{pfad(poly)}" fill="{f}" stroke="{blei}" stroke-width="{m*0.005:.1f}" stroke-linejoin="round"/>'
    body += f'</g><circle cx="{sx:.0f}" cy="{sy:.0f}" r="{sr:.0f}" fill="none" stroke="{blei}" stroke-width="{m*0.01:.1f}"/>'
    body += glas_pinguin(rnd, W * 0.22, H * (0.1 if hoch else 0.15), m * (0.2 if hoch else 0.18), 165,
                         GLAS_KOERPER[2], GLAS_GESICHT[1], blei, m * 0.004, 18, 10)
    for x, y, S, dreh, _ in kolonie_reihen(rnd, W, H):
        i = rnd.randrange(len(GLAS_KOERPER))
        body += glas_pinguin(rnd, x, y, S, dreh, GLAS_KOERPER[i], GLAS_GESICHT[rnd.randrange(len(GLAS_GESICHT))],
                             blei, m * 0.0045, 22, 12)
    body += f'<rect width="{W}" height="{H}" fill="url(#licht)"/><rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def scherenschnitt(W, H):
    import math
    rnd = random.Random(3)
    m = min(W, H)
    defs = grund(W, H, "#151A2E", C['night0']) + koerner(W, H)
    defs += f'<filter id="papier" x="-20%" y="-20%" width="140%" height="140%"><feDropShadow dx="{m*0.004:.1f}" dy="{m*0.007:.1f}" stdDeviation="{m*0.005:.1f}" flood-color="#000" flood-opacity=".5"/></filter>'
    farben = [C['ember'], C['amber'], C['rose'], C['teal'], C['ice'], C['violet'], C['snow']]
    body = f'<rect width="{W}" height="{H}" fill="url(#bg)"/><g filter="url(#papier)">'

    def alge(bx, by, winkel, laenge, farbe, kruemmung):
        breite = laenge * 0.2
        lappen = rnd.choice([7, 9, 11])
        links, rechts = [], []
        x, y = bx, by
        schritt = laenge / 40
        for i in range(41):
            t = i / 40
            a = math.radians(winkel) + kruemmung * t
            nx, ny = -math.sin(a), math.cos(a)
            huelle = breite * (0.12 + 0.88 * math.sin(math.pi * min(t * 1.15, 1)) ** 0.6)
            welle = math.sin(lappen * math.pi * t)
            wl = huelle * (0.22 + 0.78 * max(0.0, welle) ** 0.7)
            wr = huelle * (0.22 + 0.78 * max(0.0, -welle) ** 0.7)
            links.append((x + nx * wl, y + ny * wl))
            rechts.append((x - nx * wr, y - ny * wr))
            x += math.cos(a) * schritt
            y += math.sin(a) * schritt
        return f'<path d="{glatt(links + rechts[::-1])}" fill="{farbe}"/>'

    def stern(x, y, r, farbe):
        k = rnd.randint(5, 7)
        pts = []
        for i in range(2 * k):
            a = math.pi * i / k + rnd.uniform(-0.12, 0.12)
            rr = r * (rnd.uniform(0.85, 1.15) if i % 2 == 0 else rnd.uniform(0.35, 0.5))
            pts.append((x + math.cos(a) * rr, y + math.sin(a) * rr))
        return f'<path d="{pfad(pts)}" fill="{farbe}" stroke="{farbe}" stroke-width="{r*0.08:.1f}" stroke-linejoin="round"/>'

    def pinguin(x, y, groesse, dreh, farbe):
        s = groesse / 120
        return (f'<g transform="translate({x:.0f} {y:.0f}) rotate({dreh}) scale({s:.4f}) translate(-60 -60)">'
                f'<path d="{KOERPER} {GESICHT}" fill="{farbe}" fill-rule="evenodd"/>'
                f'<path d="M52 53 L68 53 L60 63 Z" fill="{C["ember"]}"/></g>')

    if H > W:
        algen = [(.08, 1.03, -84, 1.35, 0.25), (.38, 1.03, -95, 0.95, -0.2), (.66, 1.03, -88, 1.2, 0.2),
                 (.94, 1.03, -100, 1.5, -0.3)]
    else:
        algen = [(.05, 1.03, -80, .95, 0.25), (.2, 1.03, -95, .65, -0.2), (.36, 1.03, -86, .85, 0.2),
                 (.64, 1.03, -94, .7, -0.25), (.8, 1.03, -84, .9, 0.2), (.95, 1.03, -100, .75, -0.3)]
    for i, (fx, fy, wk, lf, kr) in enumerate(algen):
        body += alge(W * fx, H * fy, wk, m * lf, farben[(i * 3) % len(farben)], kr)
    for _ in range(9):
        body += stern(rnd.uniform(0.08, 0.92) * W, rnd.uniform(0.06, 0.94) * H, m * rnd.uniform(0.025, 0.05), rnd.choice(farben))
    if H > W:
        body += pinguin(W * .58, H * .27, m * .62, 10, C['amber'])
        body += pinguin(W * .3, H * .5, m * .4, -12, C['ice'])
    else:
        body += pinguin(W * .5, H * .36, m * .5, 8, C['amber'])
        body += pinguin(W * .27, H * .3, m * .3, -12, C['ice'])
        body += pinguin(W * .74, H * .26, m * .26, 14, C['rose'])
    body += '</g>'
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


def bauhaus(W, H):
    import math
    rnd = random.Random(21)
    m = min(W, H)
    hoch = H > W
    t = m / (4 if hoch else 5)
    cols, rows = math.ceil(W / t), math.ceil(H / t)
    ox, oy = (W - cols * t) / 2, (H - rows * t) / 2
    dunkel = ["#151922", "#1E2430", "#2B313A"]
    bunt = [C['teal'], C['violet'], C['rose'], C['ember'], C['amber'], C['ice'], C['snow']]
    defs = koerner(W, H)
    body = ""
    for r in range(rows):
        for c in range(cols):
            x, y = ox + c * t, oy + r * t
            bg = rnd.choice(dunkel) if rnd.random() < 0.55 else rnd.choice(bunt)
            fg = rnd.choice([f for f in bunt if f != bg])
            if bg in (C['snow'], C['ice'], C['amber']) and rnd.random() < 0.5:
                fg = C['coal']
            dreh = rnd.choice([0, 90, 180, 270])
            art = rnd.choices(["viertel", "halb", "kreis", "schnabel", "fuesse", "diagonal", "gesicht"],
                              [4, 4, 3, 2, 2, 3, 1])[0]
            body += f'<rect x="{x:.1f}" y="{y:.1f}" width="{t+1:.1f}" height="{t+1:.1f}" fill="{bg}"/>'
            g = f'<g transform="rotate({dreh} {x+t/2:.1f} {y+t/2:.1f})">'
            if art == "viertel":
                g += f'<path d="M{x:.1f} {y:.1f} L{x+t:.1f} {y:.1f} A{t:.1f} {t:.1f} 0 0 1 {x:.1f} {y+t:.1f} Z" fill="{fg}"/>'
            elif art == "halb":
                g += f'<path d="M{x:.1f} {y+t:.1f} A{t/2:.1f} {t/2:.1f} 0 0 1 {x+t:.1f} {y+t:.1f} Z" fill="{fg}"/>'
            elif art == "kreis":
                g += f'<circle cx="{x+t/2:.1f}" cy="{y+t/2:.1f}" r="{t*0.32:.1f}" fill="{fg}"/>'
                if rnd.random() < 0.5:
                    g += f'<circle cx="{x+t*0.56:.1f}" cy="{y+t*0.46:.1f}" r="{t*0.1:.1f}" fill="{bg}"/>'
            elif art == "schnabel":
                g += f'<path d="M{x+t*.18:.1f} {y+t*.28:.1f} L{x+t*.82:.1f} {y+t*.28:.1f} L{x+t*.5:.1f} {y+t*.76:.1f} Z" fill="{fg}"/>'
            elif art == "fuesse":
                for fx in (0.12, 0.56):
                    g += f'<rect x="{x+t*fx:.1f}" y="{y+t*.6:.1f}" width="{t*.32:.1f}" height="{t*.15:.1f}" rx="{t*.075:.1f}" fill="{fg}"/>'
            elif art == "diagonal":
                g += f'<path d="M{x:.1f} {y:.1f} L{x+t:.1f} {y:.1f} L{x:.1f} {y+t:.1f} Z" fill="{fg}"/>'
            g += '</g>'
            if art == "gesicht":
                bg2 = C['coal']
                s = t * 0.62 / 44
                g = (f'<rect x="{x:.1f}" y="{y:.1f}" width="{t+1:.1f}" height="{t+1:.1f}" fill="{bg2}"/>'
                     f'<path d="{maske(x+t/2, y+t*.5, t*.62)}" fill="{C["snow"]}"/>'
                     f'<circle cx="{x+t/2-9*s:.1f}" cy="{y+t*.5-10*s:.1f}" r="{3.4*s:.1f}" fill="{bg2}"/>'
                     f'<circle cx="{x+t/2+9*s:.1f}" cy="{y+t*.5-10*s:.1f}" r="{3.4*s:.1f}" fill="{bg2}"/>'
                     f'<path d="M{x+t/2-7*s:.1f} {y+t*.5-3*s:.1f} L{x+t/2+7*s:.1f} {y+t*.5-3*s:.1f} L{x+t/2:.1f} {y+t*.5+6*s:.1f} Z" fill="{C["ember"]}"/>')
            body += g
    body += f'<rect width="{W}" height="{H}" filter="url(#grain)"/>'
    return defs, body


MOTIVE = dict(polarlicht=polarlicht, kolonie=kolonie, glut=glut, konturen=konturen, bootbild=bootbild,
              kubismus=kubismus, glasfenster=glasfenster, kubismus_kolonie=kubismus_kolonie, glas_kolonie=glas_kolonie, scherenschnitt=scherenschnitt, bauhaus=bauhaus)


def render(name, fn, W, H, font):
    defs, body = fn(W, H)
    if NACHT:
        f = lambda a: f'type="gamma" amplitude="{a:.2f}" exponent="{NACHT_E}"'
        defs += (f'<filter id="nacht" filterUnits="userSpaceOnUse" x="0" y="0" width="{W}" height="{H}" '
                 f'color-interpolation-filters="sRGB"><feColorMatrix type="saturate" values="{NACHT_S}"/>'
                 f'<feComponentTransfer><feFuncR {f(NACHT_A * 0.92)}/><feFuncG {f(NACHT_A * 0.96)}/>'
                 f'<feFuncB {f(NACHT_A * 1.08)}/></feComponentTransfer></filter>')
        body = f'<g filter="url(#nacht)">{body}</g>'
        name += "-nacht"
    html = f'''<!doctype html><html><head><meta charset="utf-8"><style>
@font-face{{font-family:Rubik;font-weight:700;src:url(data:font/woff2;base64,{font}) format("woff2")}}
html,body{{margin:0;padding:0;overflow:hidden;background:#000}}</style></head><body>
<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" style="display:block"><defs>{defs}</defs>{body}</svg></body></html>'''
    ziel = os.path.abspath(f"{name}-{W}x{H}.png")
    with tempfile.NamedTemporaryFile("w", suffix=".html", delete=False) as f:
        f.write(html)
        pfad = f.name
    try:
        subprocess.run(["chromium", "--headless", "--disable-gpu", "--hide-scrollbars",
                        "--force-device-scale-factor=1", f"--window-size={W},{H}",
                        f"--screenshot={ziel}", "file://" + pfad],
                       check=True, timeout=120, capture_output=True)
    finally:
        os.unlink(pfad)
    print(ziel)


def main():
    global NACHT
    args = sys.argv[1:]
    if args and args[0] == "--nacht":
        NACHT = True
        args = args[1:]
    font = base64.b64encode(open(args[0], "rb").read()).decode()
    namen = args[1:] or list(MOTIVE)
    for n in namen:
        for W, H in GROESSEN:
            render(n, MOTIVE[n], W, H, font)


if __name__ == "__main__":
    main()
