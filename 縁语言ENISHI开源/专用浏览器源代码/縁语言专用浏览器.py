#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""<LANG> 専用ブラウザ（Python / tkinter）

  python browser/<lang>_browser.py                 窓を開く
  python browser/<lang>_browser.py calc            そのルートを開く
  python browser/<lang>_browser.py --selftest      窓なしで全ルート検証、結果を 1 行 JSON で
  python browser/<lang>_browser.py --shot out.png  窓なしで 1 枚に描いて PNG 保存

このブラウザは HTML を解釈しない。エンジンの /doc/<route> が返す「文書木」を
自前で描く。URL は enishi://<route> というこの言語だけの体系。
エンジンは自分で起動し、終了時に必ず止める（ポートは空きを自動で選ぶ）。
"""
from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import time
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
LANGDIR = os.path.dirname(HERE)
NAME = os.path.basename(LANGDIR)
SCHEME = "enishi"
TITLE = "縁"
ROUTES = ["calc", "forum", "demo", "zoo"]

# 解释器位置：开源包里在「解释器可执行程序/縁语言解释器.exe」。
# 依次尝试几种可能，不把目录摆放写死。
_EXE_CANDS = [
    os.environ.get("ENISHI_EXE") or "",
    os.path.join(LANGDIR, "解释器可执行程序", "縁语言解释器.exe"),
    os.path.join(LANGDIR, "縁语言解释器.exe"),
    os.path.join(LANGDIR, "enishi.exe"),
    os.path.join(LANGDIR, NAME + ".exe"),
]
EXE = next((p for p in _EXE_CANDS if p and os.path.isfile(p)), _EXE_CANDS[1])

THEME = {
    "bg": "#12100f",
    "fg": "#efe6dd",
    "accent": "#e0a06a",
    "card": "#1d1917",
    "line": "#3a312c",
    "muted": "#a08f80",
}
FONT_CANDIDATES = [
    r"C:\Windows\Fonts\YuGothM.ttc",
    r"C:\Windows\Fonts\meiryo.ttc",
    r"C:\Windows\Fonts\msgothic.ttc",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
]


# ---------------------------------------------------------------- エンジン
def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Engine:
    def __init__(self):
        self.port = free_port()
        self.proc = None

    def start(self):
        if not os.path.isfile(EXE):
            raise SystemExit(f"エンジンがありません: {EXE}\nまず tools/build.py を実行してください。")
        self.proc = subprocess.Popen([EXE, "serve", "--port", str(self.port)],
                                     cwd=LANGDIR, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        for _ in range(150):
            try:
                self.get("/meta")
                return self
            except Exception:
                if self.proc.poll() is not None:
                    raise SystemExit("エンジンが起動しませんでした")
                time.sleep(0.1)
        raise SystemExit("エンジンが応答しません（タイムアウト）")

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()

    def get(self, path: str) -> str:
        url = f"http://127.0.0.1:{self.port}{path}"
        with urllib.request.urlopen(url, timeout=20) as r:
            return r.read().decode("utf-8", "replace")

    def doc(self, route: str, query=None) -> dict:
        q = urllib.parse.urlencode(query or {})
        path = f"/doc/{route}" + (f"?{q}" if q else "")
        return json.loads(self.get(path))


def url_of(route: str, query=None) -> str:
    q = urllib.parse.urlencode(query or {})
    return f"{SCHEME}://{route}" + (f"?{q}" if q else "")


def parse_url(url: str):
    rest = url[len(SCHEME) + 3:] if url.startswith(SCHEME + "://") else url
    if "?" in rest:
        route, qs = rest.split("?", 1)
        query = dict(urllib.parse.parse_qsl(qs))
    else:
        route, query = rest, {}
    return route.strip("/") or ROUTES[0], query


# ---------------------------------------------------------------- 文書木の道具
NODE_TYPES = {"page", "stack", "row", "card", "h1", "h2", "h3", "p", "muted",
              "text", "code", "list", "table", "kv", "form", "link", "hr",
              "br", "raw"}
FIELD_KINDS = {"text", "number", "textarea", "select", "hidden"}


def _cells(value):
    """表のセル列は「ノード」か「文字列」の配列。"""
    if not isinstance(value, list):
        return []
    return value


def validate_doc(doc, depth=0, problems=None):
    if problems is None:
        problems = []
    if depth > 24:
        problems.append(f"深すぎる文書木 (depth {depth})")
        return problems
    if isinstance(doc, list):
        for x in doc:
            validate_doc(x, depth + 1, problems)
        return problems
    if isinstance(doc, str):
        return problems
    if not isinstance(doc, dict):
        problems.append(f"ノードが辞書でも文字列でもない: {type(doc).__name__}")
        return problems
    t = doc.get("type")
    if t not in NODE_TYPES:
        problems.append(f"未知のノード型: {t!r}")
        return problems

    def kids(key):
        v = doc.get(key)
        if v is None:
            return
        if not isinstance(v, list):
            problems.append(f"{t}.{key} が配列でない")
            return
        for x in v:
            validate_doc(x, depth + 1, problems)

    if t in ("page", "stack", "row", "card"):
        kids("children")
    if t == "list":
        kids("items")
    if t == "table":
        kids("head")
        rows = doc.get("rows")
        if not isinstance(rows, list):
            problems.append("table.rows が配列でない")
        else:
            for row in rows:
                if isinstance(row, list):
                    for cell in row:
                        validate_doc(cell, depth + 1, problems)
                else:
                    validate_doc(row, depth + 1, problems)
    if t == "kv":
        items = doc.get("items")
        if not isinstance(items, list):
            problems.append("kv.items が配列でない")
        else:
            for pair in items:
                if not isinstance(pair, list) or len(pair) < 2:
                    problems.append("kv.items の要素が [項目, 値] でない")
                    continue
                validate_doc(pair[0], depth + 1, problems)
                validate_doc(pair[1], depth + 1, problems)
    if t == "form":
        if not doc.get("action"):
            problems.append("form に action が無い")
        fields = doc.get("fields")
        if not isinstance(fields, list):
            problems.append("form.fields が配列でない")
        else:
            for fld in fields:
                if not isinstance(fld, dict):
                    problems.append("form.fields の要素が辞書でない")
                    continue
                if not fld.get("name"):
                    problems.append("field に name が無い")
                k = fld.get("kind") or "text"
                if k not in FIELD_KINDS:
                    problems.append(f"field の kind が未知: {k!r}")
    if t in ("h1", "h2", "h3", "p", "muted", "text", "code", "raw") and "text" not in doc:
        problems.append(f"{t} に text が無い")
    return problems


def text_of(doc) -> str:
    out = []

    def walk(n):
        if isinstance(n, list):
            for x in n:
                walk(x)
            return
        if isinstance(n, str):
            out.append(n)
            return
        if not isinstance(n, dict):
            return
        for k in ("text", "title", "label", "submit", "value"):
            if isinstance(n.get(k), str):
                out.append(n[k])
        for k in ("children", "items", "rows", "head"):
            walk(n.get(k))
        opts = n.get("options")
        if isinstance(opts, list):
            for o in opts:
                if isinstance(o, str):
                    out.append(o)
                elif isinstance(o, dict):
                    out.append(str(o.get("label") or o.get("value") or ""))

    walk(doc)
    return "\n".join(out)


def block_text(n) -> str:
    if isinstance(n, str):
        return n
    if isinstance(n, dict):
        if isinstance(n.get("text"), str) and n["text"]:
            return n["text"]
        return text_of(n)
    return text_of(n)


# ---------------------------------------------------------------- tkinter 描画
def make_gui(engine: Engine):
    import tkinter as tk
    from tkinter import ttk, font as tkfont

    root = tk.Tk()
    root.title(f"{TITLE} ブラウザ — {SCHEME}://")
    root.geometry("1000x780")
    root.configure(bg=THEME["bg"])
    try:
        tkfont.nametofont("TkDefaultFont").configure(family="Yu Gothic UI", size=10)
    except Exception:
        pass

    history = []
    pos = {"i": -1}
    url_var = tk.StringVar(value=url_of(ROUTES[0]))
    status = tk.StringVar(value=f"{TITLE} ・ {SCHEME}://")

    bar = tk.Frame(root, bg=THEME["card"])
    bar.pack(side="top", fill="x")
    wrap = tk.Frame(root, bg=THEME["bg"])
    wrap.pack(side="top", fill="both", expand=True)
    canvas = tk.Canvas(wrap, bg=THEME["bg"], highlightthickness=0)
    scroll = ttk.Scrollbar(wrap, orient="vertical", command=canvas.yview)
    body = tk.Frame(canvas, bg=THEME["bg"])
    body.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
    canvas.create_window((0, 0), window=body, anchor="nw")
    canvas.configure(yscrollcommand=scroll.set)
    canvas.pack(side="left", fill="both", expand=True)
    scroll.pack(side="right", fill="y")
    canvas.bind_all("<MouseWheel>", lambda e: canvas.yview_scroll(int(-e.delta / 120), "units"))

    def clear():
        for w in body.winfo_children():
            w.destroy()

    def lbl(parent, text, size=10, bold=False, color=None, wrap_=940, mono=False, padx=18):
        f = ("Consolas" if mono else "Yu Gothic UI", size, "bold" if bold else "normal")
        w = tk.Label(parent, text=text, bg=parent["bg"], fg=color or THEME["fg"],
                     font=f, wraplength=wrap_, justify="left", anchor="w")
        w.pack(fill="x", padx=padx, pady=2)
        return w

    def go(url: str, push=True):
        route, query = parse_url(url)
        try:
            res = engine.doc(route, query)
        except Exception as e:
            clear()
            lbl(body, f"読み込みに失敗しました: {e}", color="#ff6b6b")
            return
        doc = res.get("doc") or {}
        title = res.get("title") or route
        root.title(f"{TITLE} ブラウザ — {title} ({SCHEME}://{route})")
        url_var.set(url_of(route, query))
        status.set(f"{res.get('status', 200)} ・ {title} ・ {SCHEME}://{route}")
        if push:
            del history[pos["i"] + 1:]
            history.append(url)
            pos["i"] = len(history) - 1
        clear()
        render(body, doc, 0)

    def render(parent, n, depth):
        if isinstance(n, list):
            for x in n:
                render(parent, x, depth)
            return
        if isinstance(n, str):
            lbl(parent, n)
            return
        if not isinstance(n, dict):
            return
        t = n.get("type", "p")
        pad = 18 + depth * 14
        if t in ("page", "stack"):
            for c in n.get("children") or []:
                render(parent, c, depth)
        elif t == "row":
            r = tk.Frame(parent, bg=THEME["bg"])
            r.pack(fill="x", padx=pad, pady=4)
            for c in n.get("children") or []:
                cell = tk.Frame(r, bg=THEME["bg"])
                cell.pack(side="left", fill="both", expand=True, padx=6)
                tk.Label(cell, text=block_text(c)[:500], bg=THEME["bg"], fg=THEME["fg"],
                         font=("Yu Gothic UI", 10), wraplength=290, justify="left",
                         anchor="w").pack(fill="x")
        elif t == "card":
            f = tk.Frame(parent, bg=THEME["card"], highlightbackground=THEME["line"],
                         highlightthickness=1)
            f.pack(fill="x", padx=pad, pady=6)
            if n.get("text"):
                tk.Label(f, text=str(n["text"]), bg=THEME["card"], fg=THEME["accent"],
                         font=("Yu Gothic UI", 11, "bold"), anchor="w",
                         justify="left", wraplength=860).pack(fill="x", padx=12, pady=(8, 2))
            for c in n.get("children") or []:
                render(f, c, depth + 1)
        elif t == "h1":
            lbl(parent, n.get("text", ""), size=17, bold=True, color=THEME["accent"])
        elif t == "h2":
            lbl(parent, n.get("text", ""), size=14, bold=True, color=THEME["accent"])
        elif t == "h3":
            lbl(parent, n.get("text", ""), size=11, bold=True)
        elif t == "p":
            lbl(parent, n.get("text", ""))
        elif t == "muted":
            lbl(parent, n.get("text", ""), size=9, color=THEME["muted"])
        elif t == "text":
            lbl(parent, n.get("text", ""))
        elif t == "code":
            box = tk.Label(parent, text=n.get("text", ""), bg="#0b0d12", fg="#d7e0ff",
                           font=("Consolas", 9), justify="left", anchor="w",
                           wraplength=900)
            box.pack(fill="x", padx=pad, pady=5)
        elif t == "list":
            for it in n.get("items") or []:
                lbl(parent, "・" + block_text(it), padx=pad + 10)
        elif t == "table":
            head = n.get("head") or []
            rows = n.get("rows") or []
            grid = tk.Frame(parent, bg=THEME["bg"])
            grid.pack(fill="x", padx=pad, pady=6)
            for j, h in enumerate(head):
                tk.Label(grid, text=block_text(h), bg=THEME["card"], fg=THEME["accent"],
                         font=("Yu Gothic UI", 10, "bold"), relief="solid", bd=1,
                         padx=6, pady=3, wraplength=220, justify="left"
                         ).grid(row=0, column=j, sticky="nsew")
            for i, row in enumerate(rows, start=1):
                if not isinstance(row, list):
                    row = [row]
                for j, cell in enumerate(row):
                    tk.Label(grid, text=block_text(cell), bg=THEME["bg"], fg=THEME["fg"],
                             font=("Yu Gothic UI", 10), relief="solid", bd=1,
                             padx=6, pady=3, wraplength=220, justify="left"
                             ).grid(row=i, column=j, sticky="nsew")
        elif t == "kv":
            grid = tk.Frame(parent, bg=THEME["bg"])
            grid.pack(fill="x", padx=pad, pady=4)
            for i, pair in enumerate(n.get("items") or []):
                k = pair[0] if isinstance(pair, list) and pair else ""
                v = pair[1] if isinstance(pair, list) and len(pair) > 1 else ""
                tk.Label(grid, text=block_text(k), bg=THEME["card"], fg=THEME["muted"],
                         font=("Yu Gothic UI", 10), padx=8, pady=2, wraplength=240,
                         justify="left", anchor="w").grid(row=i, column=0, sticky="nsew")
                tk.Label(grid, text=block_text(v), bg=THEME["bg"], fg=THEME["fg"],
                         font=("Yu Gothic UI", 10), padx=8, pady=2, wraplength=620,
                         justify="left", anchor="w").grid(row=i, column=1, sticky="nsew")
        elif t == "form":
            f = tk.Frame(parent, bg=THEME["card"], highlightbackground=THEME["line"],
                         highlightthickness=1)
            f.pack(fill="x", padx=pad, pady=8)
            entries = {}
            action = (n.get("action") or "/" + ROUTES[0]).strip("/")

            def submit(action=action, entries=entries):
                q = {}
                for k, w in entries.items():
                    q[k] = w.get() if isinstance(w, tk.StringVar) else w.get("1.0", "end").strip()
                go(url_of(action, q))

            for fld in n.get("fields") or []:
                rowf = tk.Frame(f, bg=THEME["card"])
                rowf.pack(fill="x", padx=10, pady=3)
                tk.Label(rowf, text=str(fld.get("label") or fld.get("name") or ""),
                         bg=THEME["card"], fg=THEME["muted"], width=12, anchor="w",
                         font=("Yu Gothic UI", 10)).pack(side="left")
                kind = fld.get("kind") or "text"
                name = fld.get("name") or "q"
                val = str(fld.get("value") or "")
                if kind == "select":
                    opts = [o if isinstance(o, str) else str(o.get("value", ""))
                            for o in (fld.get("options") or [])]
                    var = tk.StringVar(value=val if val in opts else (opts[0] if opts else ""))
                    ttk.Combobox(rowf, values=opts, textvariable=var, width=24).pack(side="left")
                    entries[name] = var
                elif kind == "textarea":
                    w = tk.Text(rowf, height=3, width=52, bg="#0f1115", fg=THEME["fg"],
                                insertbackground=THEME["fg"], relief="flat")
                    w.insert("1.0", val)
                    w.pack(side="left", fill="x", expand=True)
                    entries[name] = w
                elif kind == "hidden":
                    var = tk.StringVar(value=val)
                    entries[name] = var
                else:
                    var = tk.StringVar(value=val)
                    tk.Entry(rowf, textvariable=var, width=32, bg="#0f1115", fg=THEME["fg"],
                             insertbackground=THEME["fg"], relief="flat").pack(side="left")
                    entries[name] = var
            tk.Button(f, text=n.get("submit") or "送信", command=submit,
                      bg=THEME["accent"], fg="#0b0d12", relief="flat", padx=14, pady=4,
                      font=("Yu Gothic UI", 10, "bold")).pack(anchor="w", padx=10, pady=(4, 10))
        elif t == "link":
            href = n.get("href") or ""
            tk.Button(parent, text=n.get("text") or href, fg=THEME["accent"], bg=THEME["bg"],
                      relief="flat", anchor="w",
                      command=lambda h=href: go(h.lstrip("/"))).pack(fill="x", padx=pad, pady=1)
        elif t == "hr":
            tk.Frame(parent, bg=THEME["line"], height=1).pack(fill="x", padx=pad, pady=8)
        elif t == "br":
            lbl(parent, " ")
        elif t == "raw":
            lbl(parent, n.get("text", ""), mono=True)

    def back():
        if pos["i"] > 0:
            pos["i"] -= 1
            go(history[pos["i"]], push=False)

    def fwd():
        if pos["i"] < len(history) - 1:
            pos["i"] += 1
            go(history[pos["i"]], push=False)

    def mk(text, cmd):
        return tk.Button(bar, text=text, command=cmd, bg=THEME["card"], fg=THEME["fg"],
                         activebackground=THEME["accent"], relief="flat", padx=10, pady=3)

    mk("←", back).pack(side="left", padx=(8, 2), pady=5)
    mk("→", fwd).pack(side="left", padx=2, pady=5)
    mk("↻", lambda: go(url_var.get(), push=False)).pack(side="left", padx=2, pady=5)
    tk.Label(bar, text=SCHEME + "://", bg=THEME["card"], fg=THEME["accent"],
             font=("Consolas", 10, "bold")).pack(side="left", padx=(8, 0))
    ent = tk.Entry(bar, textvariable=url_var, bg="#0f1115", fg=THEME["fg"],
                   insertbackground=THEME["fg"], relief="flat", font=("Consolas", 10))
    ent.pack(side="left", fill="x", expand=True, padx=8, pady=5)
    ent.bind("<Return>", lambda e: go(url_var.get()))
    tk.Label(root, textvariable=status, bg=THEME["card"], fg=THEME["muted"], anchor="w",
             font=("Yu Gothic UI", 9)).pack(side="bottom", fill="x")

    start = ROUTES[0]
    for a in sys.argv[1:]:
        if not a.startswith("-"):
            start = a
    go(url_of(start))
    root.mainloop()


# ---------------------------------------------------------------- ヘッドレス撮影
def pick_font(size):
    from PIL import ImageFont
    for p in FONT_CANDIDATES:
        if os.path.isfile(p):
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                continue
    return ImageFont.load_default()


def shoot(doc: dict, out: str, width=1000):
    from PIL import Image, ImageDraw

    W = width
    pad = 26
    blocks = []

    def collect(n, depth=0):
        if isinstance(n, list):
            for x in n:
                collect(x, depth)
            return
        if isinstance(n, str):
            blocks.append(("p", (n, 12, THEME["fg"], depth)))
            return
        if not isinstance(n, dict):
            return
        t = n.get("type", "p")
        if t in ("page", "stack"):
            for c in n.get("children") or []:
                collect(c, depth)
        elif t == "row":
            for c in n.get("children") or []:
                collect(c, depth)
        elif t == "card":
            blocks.append(("card", (n, depth)))
        elif t == "h1":
            blocks.append(("p", (n.get("text", ""), 22, THEME["accent"], depth)))
        elif t == "h2":
            blocks.append(("p", (n.get("text", ""), 17, THEME["accent"], depth)))
        elif t == "h3":
            blocks.append(("p", (n.get("text", ""), 14, THEME["fg"], depth)))
        elif t in ("p", "text"):
            blocks.append(("p", (n.get("text", ""), 12, THEME["fg"], depth)))
        elif t == "muted":
            blocks.append(("p", (n.get("text", ""), 10, THEME["muted"], depth)))
        elif t == "code":
            blocks.append(("code", (n.get("text", ""), depth)))
        elif t == "list":
            for it in n.get("items") or []:
                blocks.append(("p", ("・" + block_text(it), 12, THEME["fg"], depth + 1)))
        elif t == "table":
            blocks.append(("table", (n.get("head") or [], n.get("rows") or [], depth)))
        elif t == "kv":
            blocks.append(("kv", (n.get("items") or [], depth)))
        elif t == "form":
            blocks.append(("form", (n, depth)))
        elif t == "link":
            blocks.append(("p", (n.get("text") or n.get("href", ""), 12, THEME["accent"], depth)))
        elif t == "hr":
            blocks.append(("hr", depth))
        elif t == "br":
            blocks.append(("p", ("", 8, THEME["fg"], depth)))
        elif t == "raw":
            blocks.append(("code", (n.get("text", ""), depth)))

    collect(doc)

    font_cache = {}

    def F(size):
        if size not in font_cache:
            font_cache[size] = pick_font(size)
        return font_cache[size]

    tmp = ImageDraw.Draw(Image.new("RGB", (10, 10)))

    def wrap_text(text, size, maxw):
        f = F(size)
        lines = []
        for raw in str(text).split("\n"):
            cur = ""
            for ch in raw:
                if tmp.textlength(cur + ch, font=f) > maxw and cur:
                    lines.append(cur)
                    cur = ch
                else:
                    cur += ch
            lines.append(cur)
        return lines or [""]

    y = 52
    layout = []
    for kind, payload in blocks:
        if kind == "p":
            text, size, color, depth = payload
            lines = wrap_text(text, size, W - 2 * pad - depth * 14)
            h = max(16, (size + 7) * len(lines))
            layout.append((kind, payload, y, h, lines))
            y += h + 6
        elif kind == "code":
            text, depth = payload
            lines = wrap_text(text, 10, W - 2 * pad)
            h = 15 * len(lines) + 18
            layout.append((kind, payload, y, h, lines))
            y += h + 8
        elif kind == "table":
            head, rows, depth = payload
            ncol = max([len(head)] + [len(r) if isinstance(r, list) else 1 for r in rows]) or 1
            cw = (W - 2 * pad) // ncol
            hh = 0
            for r in [head] + [r if isinstance(r, list) else [r] for r in rows]:
                mx = 1
                for c in r:
                    mx = max(mx, len(wrap_text(block_text(c), 11, cw - 12)))
                hh += mx * 16 + 10
            layout.append((kind, payload, y, hh, None))
            y += hh + 10
        elif kind == "kv":
            items, depth = payload
            h = max(1, len(items)) * 28 + 10
            layout.append((kind, payload, y, h, None))
            y += h + 10
        elif kind == "form":
            n, depth = payload
            h = 24 + 32 * max(1, len(n.get("fields") or [])) + 44
            layout.append((kind, payload, y, h, None))
            y += h + 12
        elif kind == "card":
            n, depth = payload
            h = 14
            if n.get("text"):
                h += 26
            for c in n.get("children") or []:
                h += 22 * max(1, len(wrap_text(block_text(c), 11, W - 2 * pad - 44)))
            layout.append((kind, payload, y, h + 12, None))
            y += h + 18
        elif kind == "hr":
            layout.append((kind, payload, y, 12, None))
            y += 20

    H = y + 60
    img = Image.new("RGB", (W, H), THEME["bg"])
    d = ImageDraw.Draw(img)
    d.rectangle([0, 0, W, 44], fill=THEME["card"])
    d.text((16, 13), f"{TITLE} ブラウザ   {SCHEME}://", fill=THEME["accent"], font=F(14))
    d.line([0, 44, W, 44], fill=THEME["line"], width=1)

    for kind, payload, top, h, lines in layout:
        if kind == "p":
            text, size, color, depth = payload
            yy = top
            for ln in lines or [""]:
                d.text((pad + depth * 14, yy), ln, fill=color, font=F(size))
                yy += size + 7
        elif kind == "code":
            text, depth = payload
            d.rectangle([pad, top, W - pad, top + h], fill="#0b0d12", outline=THEME["line"])
            yy = top + 9
            for ln in lines or [""]:
                d.text((pad + 12, yy), ln, fill="#d7e0ff", font=F(10))
                yy += 15
        elif kind == "table":
            head, rows, depth = payload
            ncol = max([len(head)] + [len(r) if isinstance(r, list) else 1 for r in rows]) or 1
            cw = (W - 2 * pad) // ncol
            yy = top
            for ri, r in enumerate([head] + [r if isinstance(r, list) else [r] for r in rows]):
                cells = r if isinstance(r, list) else [r]
                wrapped = []
                mx = 1
                for ci in range(ncol):
                    c = cells[ci] if ci < len(cells) else ""
                    wl = wrap_text(block_text(c), 11, cw - 14)
                    wrapped.append(wl)
                    mx = max(mx, len(wl))
                rh = mx * 17 + 10
                for ci in range(ncol):
                    x0 = pad + ci * cw
                    d.rectangle([x0, yy, x0 + cw, yy + rh],
                                fill=THEME["card"] if ri == 0 else THEME["bg"],
                                outline=THEME["line"])
                    ty = yy + 5
                    for ln in wrapped[ci]:
                        d.text((x0 + 7, ty), ln,
                               fill=THEME["accent"] if ri == 0 else THEME["fg"], font=F(11))
                        ty += 17
                yy += rh
        elif kind == "kv":
            items, depth = payload
            yy = top
            for pair in items:
                k = pair[0] if isinstance(pair, list) and pair else ""
                v = pair[1] if isinstance(pair, list) and len(pair) > 1 else ""
                d.rectangle([pad, yy, pad + 230, yy + 26], fill=THEME["card"], outline=THEME["line"])
                d.rectangle([pad + 230, yy, W - pad, yy + 26], outline=THEME["line"])
                d.text((pad + 9, yy + 6), block_text(k)[:24], fill=THEME["muted"], font=F(11))
                d.text((pad + 238, yy + 6), block_text(v)[:64], fill=THEME["fg"], font=F(11))
                yy += 28
        elif kind == "form":
            n, depth = payload
            d.rectangle([pad, top, W - pad, top + h], fill=THEME["card"], outline=THEME["line"])
            yy = top + 12
            for fld in n.get("fields") or []:
                lab = str(fld.get("label") or fld.get("name") or "")
                d.text((pad + 14, yy + 5), lab[:16], fill=THEME["muted"], font=F(11))
                d.rectangle([pad + 170, yy, pad + 560, yy + 26], fill="#0f1115",
                            outline=THEME["line"])
                d.text((pad + 178, yy + 6), str(fld.get("value") or "")[:44],
                       fill=THEME["fg"], font=F(11))
                yy += 32
            d.rectangle([pad + 170, yy + 4, pad + 292, yy + 32], fill=THEME["accent"])
            d.text((pad + 184, yy + 11), str(n.get("submit") or "送信")[:9],
                   fill="#0b0d12", font=F(11))
        elif kind == "card":
            n, depth = payload
            d.rectangle([pad, top, W - pad, top + h], fill=THEME["card"], outline=THEME["line"])
            yy = top + 8
            if n.get("text"):
                d.text((pad + 16, yy), str(n["text"]), fill=THEME["accent"], font=F(13))
                yy += 26
            for c in n.get("children") or []:
                for ln in wrap_text(block_text(c), 11, W - 2 * pad - 44):
                    d.text((pad + 16, yy), ln, fill=THEME["fg"], font=F(11))
                    yy += 22
        elif kind == "hr":
            d.line([pad, top, W - pad, top], fill=THEME["line"])
    d.text((pad, H - 34), f"GOI / {NAME} / {SCHEME}:// ・ 文書木 {len(blocks)} ブロックを描画",
           fill=THEME["muted"], font=F(9))
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    img.save(out)
    return out


# ---------------------------------------------------------------- 自己試験
def selftest() -> int:
    eng = Engine().start()
    out = {"ok": False, "scheme": SCHEME, "lang": NAME, "routes": [], "problems": []}
    try:
        for route in ROUTES:
            item = {"route": route}
            try:
                res = eng.doc(route)
                doc = res.get("doc") or {}
                probs = validate_doc(doc)
                item.update({
                    "status": res.get("status", 200),
                    "title": res.get("title", ""),
                    "chars": len(text_of(doc)),
                    "nodes_ok": not probs,
                    "problems": probs[:6],
                })
                if route == "calc":
                    r2 = eng.doc("calc", {"a": "6", "op": "*", "b": "7"})
                    item["calc_42"] = "42" in text_of(r2.get("doc") or {})
                    if not item["calc_42"]:
                        item["problems"].append("calc の 6*7 が 42 にならない")
                if route == "forum":
                    item["has_form"] = '"form"' in json.dumps(doc, ensure_ascii=False)
                if probs:
                    out["problems"].append(f"{route}: {probs[:3]}")
            except Exception as e:
                item["error"] = str(e)
                out["problems"].append(f"{route}: {e}")
            out["routes"].append(item)
        out["ok"] = not out["problems"]
        print(json.dumps(out, ensure_ascii=False))
        return 0 if out["ok"] else 1
    finally:
        eng.stop()


def main():
    args = sys.argv[1:]
    if "--selftest" in args:
        return selftest()
    if "--shot" in args:
        i = args.index("--shot")
        out = args[i + 1] if len(args) > i + 1 else os.path.join(LANGDIR, "web", "shot.png")
        route = next((a for a in args[1:] if not a.startswith("-") and a != out), ROUTES[0])
        eng = Engine().start()
        try:
            res = eng.doc(route)
        finally:
            eng.stop()
        path = shoot(res.get("doc") or {}, out)
        print(f"shot: {path}")
        return 0
    eng = Engine().start()
    try:
        make_gui(eng)
    finally:
        eng.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
