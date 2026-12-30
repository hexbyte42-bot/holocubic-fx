#!/usr/bin/env python3
"""Card definitions + glyph baking for the lyric hologram mode.

Default deck: short phrase cards (reference-video style -- one large
phrase at a time, alternating bold sans / serif) timed across the
3:11 studio track, to be played in sync with the song on a phone.
Full-line decks can be baked from a user-supplied .lrc file instead
(see make_lyric_data.py --lrc); no lyrics are fetched by this tool.

Each card is baked to a single 4-bit alpha bitmap: main phrase large,
sub-line small and dimmed underneath. The firmware tints the alpha
plane per card and wipes it in left-to-right.
"""
from PIL import Image, ImageDraw, ImageFont

# Artistic deck fonts (all OFL, traditional-Chinese coverage verified
# for every card glyph). Font files live outside the repo; point
# HOLO_FONTS_DIR at the directory holding them (default
# ~/workspace/fonts-src, the layout the decks were first baked with):
#   $HOLO_FONTS_DIR/marker-gothic/fonts/ttf/LXGWMarkerGothic-Regular.ttf
#   $HOLO_FONTS_DIR/wenkai-tc/fonts/TTF/LXGWWenKaiTC-Medium.ttf
#   $HOLO_FONTS_DIR/ChenYuluoyan-dehinted.ttf
# Sources: lxgw/LxgwWenkaiTC, lxgw/LxgwMarkerGothic,
# Chenyu-otf/chenyuluoyan_thin v2.0. The ChenYuluoyan copy needs its
# TrueType hinting tables stripped, which otherwise trips FreeType's
# instruction limit.
# The sub-line face is a system font and is overridden separately with
# HOLO_SUB_FONT ("path,index").
import glob as _glob
import os

_REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_F = os.environ.get("HOLO_FONTS_DIR", os.path.expanduser("~/workspace/fonts-src"))


def _chenyu():
    """The handwriting face, in preference order.

    The repo carries the vendor TTF under fonts/; FreeType rejects its
    hinting programs on the first draw ("too many function definitions",
    while truetype() itself succeeds, which makes it look like a missing
    glyph), so the -dehinted sibling that tools/dehint_font.py produces
    wins whenever it exists. HOLO_CHENYU overrides everything for
    machines that keep the fonts outside the repo.
    """
    env = os.environ.get("HOLO_CHENYU")
    if env:
        return (env, 0)
    here = os.path.join(_REPO, "fonts")
    for pat in ("ChenYuluoyan*-dehinted.ttf", "ChenYuluoyan*.ttf"):
        hits = sorted(_glob.glob(os.path.join(here, pat)))
        if hits:
            return (hits[0], 0)
    return (f"{_F}/ChenYuluoyan-dehinted.ttf", 0)


MARKER = (f"{_F}/marker-gothic/fonts/ttf/LXGWMarkerGothic-Regular.ttf", 0)  # 霞鹜漫黑
WENKAI = (f"{_F}/wenkai-tc/fonts/TTF/LXGWWenKaiTC-Medium.ttf", 0)  # kaiti
CHENYU = _chenyu()                                                  # handwriting


def _sub_font():
    spec = os.environ.get("HOLO_SUB_FONT")
    if spec:
        path, _, index = spec.partition(",")
        return (path, int(index or 0))
    return ("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 4)


SANS_REG = _sub_font()
STYLE_FONTS = {0: MARKER, 1: WENKAI, 2: CHENYU}

# Usable glyph width inside the film-strip borders, derived from the
# prism window in main/fx.h (322 px for the 25.4 mm cube) minus the two
# 22 px borders and the 10 px margin each side the 368 px window had.
# A hardcoded 304 -- the old window's value -- overlaps the borders once
# the window narrows. Re-bake BOTH decks when fx.h's WIN_W moves;
# main/lyric_data.h and pocket/cards.ts keep whatever width they were
# baked at and nothing warns you.
PRISM_WIN_W = 322
BORDER_W = 22
MAX_W = PRISM_WIN_W - 2 * BORDER_W - 38   # 240: bigger type, still inside strip inner edge

# Alpha of the dim plate behind an intro/end card's sub-line. The deck
# is 4-bit, so this has to survive quantisation to a nibble: 71/17 =
# 4.2 -> nibble 4 -> 68/255 on device, still clearly dimmer than the
# full-alpha text on top of it.
PLATE_ALPHA = 71

# Power-of-two texture height. Two rows of 108 px glyphs plus margins
# fit in 256; the old single-row deck used 128.
CANVAS_H = 256

# Title cards (intro / end) set one row at this size. The reference
# device's title line is about 6% of the window height -- roughly 20-30
# px at 322 -- sitting under a large record; a 64 px title pushed the
# artist plate off the bottom of the window.
INTRO_TITLE_SIZE = 30

# Mirrors SUPER8_OUTRO_SEC in main/super8.h: the DVD-screensaver stage
# owns the last four seconds, so the end title must finish before it.
SUPER8_OUTRO = 4.0

# Punctuation rides along with the chunk it ends; it never starts one
# and never counts toward the four-glyph screen budget.
PUNCT = " ，,。、!?；;…~～・・-"


def chunk_phrases(text):
    """Split a lyric line into phrases of at most four glyphs.

    The Super 8 gate shows three to four characters at a time, so a
    line is revealed phrase by phrase rather than all at once.
    """
    phrases, cur, n = [], "", 0
    for ch in text:
        cur += ch
        if ch not in PUNCT:
            n += 1
        if n >= 4:
            phrases.append(cur)
            cur, n = "", 0
    if cur.strip():
        phrases.append(cur)
    return phrases or [text]


def reveal_steps(phrase):
    """Cumulative reveal of one phrase, two glyphs at a time.

    散步 -> 散步聊天, exactly the step-wise append the reference
    describes; a one- or two-glyph phrase is a single step, which is
    how an emphasised single character gets its own screen.
    """
    core = phrase.rstrip(PUNCT) or phrase
    steps = [core[:k] for k in range(2, len(core) + 1, 2)]
    if not steps or steps[-1] != core:
        steps.append(core)
    if phrase != core:
        steps[-1] = phrase
    return steps
DURATION = 187.6     # legacy fallback only -- see resolve_deck()

import re

# style: 0 = LXGW Marker Gothic, 1 = WenKai kaiti, 2 = ChenYuluoyan hand.  color: 0 white, 1 amber, 2 warm pink.
# sparkle: ground light-dot intensity 0..3.  kind: 0 phrase, 1 vinyl
# title intro, 2 end title card.
# (start, end, main, sub, style, color, sparkle, kind)
DEFAULT_CARDS = [
    (0.0, 15.4,  "詩歌舞街", "MY LITTLE AIRPORT", 2, 1, 1, 1),
    (15.4, 30.9,  "再遇見", "TAI KOK TSUI", 2, 0, 1, 0),
    (30.9, 46.4,  "散步聊天", "SHAM SHUI PO", 2, 0, 1, 0),
    (46.4, 61.9,  "光點閃閃", "SYCAMORE STREET", 2, 1, 3, 0),
    (61.9, 77.3,  "當天的少年", "", 2, 2, 1, 0),
    (77.3, 92.7,  "接受改變", "", 2, 0, 1, 0),
    (92.7, 108.2,  "愛聽古典", "", 2, 0, 1, 0),
    (108.2, 123.7, "澳門生日", "MACAU", 2, 2, 1, 0),
    (123.7, 139.1, "暗光卡位", "99 COFFEE", 2, 1, 2, 0),
    (139.1, 154.6, "外地歷險", "", 2, 0, 1, 0),
    (154.6, 170.0, "控制淚腺", "", 2, 2, 1, 0),
    (170.0, 177.8, "光點閃閃", "SYCAMORE STREET", 2, 1, 3, 0),
    (177.8, 183.6, "hoo…", "", 2, 0, 2, 0),
    (183.6, 187.6, "詩歌舞街", "MY LITTLE AIRPORT", 2, 1, 1, 2),
]


def _font(spec, size):
    try:
        return ImageFont.truetype(spec[0], size, index=spec[1])
    except OSError as e:
        if "function definitions" in str(e):
            raise SystemExit(
                f"{spec[0]}: FreeType rejects this face's hinting programs.\n"
                f"  python3 tools/dehint_font.py {spec[0]}\n"
                f"The -dehinted sibling is then picked up automatically.")
        raise


def _fit_size(draw, text, spec, start_size, max_w=MAX_W):
    size = start_size
    while size > 18:
        f = _font(spec, size)
        if draw.textlength(text, font=f) <= max_w:
            return f, size
        size -= 4
    return _font(spec, size), size


def render_card(main, sub, style, main_size=None, plate=False):
    """Return (main_alpha, sub_alpha, sub_dx, sub_dy).

    Main and sub are separate alpha planes so firmware can tint the
    sub-line warm grey independently of the main colour. The
    handwriting style is thickened as a sharp dilated core plus a
    faint blurred halo (alpha = max(core, 0.4*blur(core))): the
    prism adds its own optical softness, so the baked glyph core
    must stay crisp or the result turns muddy. The halo blurs only
    the glow layer -- never the core.

    `plate` draws a dim rounded rectangle behind the sub-line, as on
    the reference device's artist credit. One alpha plane carries both,
    so the plate is baked at PLATE_ALPHA and the text at full -- the
    firmware's tint multiplies each by its own alpha.

    Size is chosen per chunk length: the Super 8 engine shows at most
    four glyphs at a time, so they can be large -- one row of up to two
    chars at 128 px, two rows of two at 108 px. Longer text (the legacy
    phrase deck) falls back to two rows at 76 px.
    """
    spec = STYLE_FONTS.get(style, WENKAI)
    n = len(main)
    if main_size is None:
        if n <= 2:
            rows, main_size = [main], 128
        elif n <= 4:
            rows, main_size = [main[:2], main[2:]], 108
        else:
            mid = n // 2
            rows, main_size = [main[:mid], main[mid:]], 76
    else:
        rows = [main]

    img = Image.new("L", (MAX_W + 24, CANVAS_H), 0)
    d = ImageDraw.Draw(img)
    y = 8
    for row in rows:
        f, size = _fit_size(d, row, spec, main_size)
        w = d.textlength(row, font=f)
        d.text(((img.width - w) / 2, y), row, font=f, fill=255)
        y += int(size * 1.28)
    if style == 2:
        from PIL import ImageChops, ImageFilter
        core = img.filter(ImageFilter.MaxFilter(3))
        glow = core.filter(ImageFilter.GaussianBlur(1.5)).point(
            lambda v: int(v * 0.30))
        img = ImageChops.lighter(core, glow)
    bbox = img.getbbox() or (0, 0, 8, 8)
    main_img = img.crop(bbox)

    sub_img, sub_dx, sub_dy = None, 0, 0
    if sub:
        # The sub-line scales with the main: a 30 px title wants a
        # ~20 px credit, the old 76 px phrase deck wanted 25.
        sub_size = 25 if main_size is None else max(14,
                                                    int(main_size * 0.66))
        simg = Image.new("L", (MAX_W + 24, 72), 0)
        sd = ImageDraw.Draw(simg)
        f = _font(SANS_REG, sub_size)
        spaced = " ".join(sub)
        w = sd.textlength(spaced, font=f)
        if w > MAX_W:
            spaced = sub
            w = sd.textlength(spaced, font=f)
        tx = (simg.width - w) / 2
        if plate:
            pad_x, pad_y = 10, 5
            sd.rounded_rectangle(
                [tx - pad_x, 4 - pad_y, tx + w + pad_x,
                 4 + sub_size + pad_y],
                radius=6, fill=PLATE_ALPHA)
        sd.text((tx, 4), spaced, font=f, fill=255)
        sb = simg.getbbox()
        if sb:
            sub_img = simg.crop(sb)
            sub_dx = sb[0] - bbox[0]
            sub_dy = (y + 8 + sb[1]) - bbox[1]
    return main_img, sub_img, sub_dx, sub_dy


def lrc_duration(path):
    """The `[length:MM:SS]` tag of an .lrc, or None when it has none.

    Whole seconds only, so this is a cross-check on the media rather than
    a substitute for it. The authoritative length is the one
    make_audio_partition.py measures on the transcoded MP3, because that
    is the byte stream the player loops on; pass it as --duration.
    """
    for line in open(path, encoding="utf-8", errors="ignore"):
        m = re.match(r"\[length:\s*(\d+):(\d+(?:\.\d+)?)\s*\]", line.strip(),
                     re.IGNORECASE)
        if m:
            return int(m.group(1)) * 60 + float(m.group(2))
    return None


def parse_lrc(path):
    """(time, text) entries of an .lrc, sorted."""
    import re
    entries = []
    for line in open(path, encoding="utf-8", errors="ignore"):
        m = re.match(r"\[(\d+):(\d+(?:\.\d+)?)\](.*)", line.strip())
        if m:
            t = int(m.group(1)) * 60 + float(m.group(2))
            text = m.group(3).strip()
            if text:
                entries.append((t, text))
    entries.sort()
    return entries


def _jieba():
    global _JIEBA
    if _JIEBA is None:
        try:
            import jieba
            jieba.setLogLevel(60)
            _JIEBA = jieba
        except ImportError:
            _JIEBA = False
    return _JIEBA


_JIEBA = None


def tokenize(text, keep=()):
    """Atomic units of a lyric line.

    English words and digits never split (the old fixed 2-char cutter
    broke `bar` into `b` + `ar` across screens). CJK goes through jieba
    so compounds like 介紹 stay one token; `keep` phrases from an
    accents/segments sidecar are forced atomic ahead of that. Without
    jieba installed, fall back to per-character tokens -- the row packer
    still balances, it just loses word awareness.
    """
    parts = [("TEXT", text)]
    for k in keep:
        if not k:
            continue
        nxt = []
        for kind, seg in parts:
            if kind != "TEXT":
                nxt.append((kind, seg))
                continue
            pieces = seg.split(k)
            for j, p in enumerate(pieces):
                if j:
                    nxt.append(("ATOM", k))
                if p:
                    nxt.append(("TEXT", p))
        parts = nxt
    toks = []
    jb = _jieba()
    for kind, seg in parts:
        if kind == "ATOM":
            toks.append(seg)
            continue
        if jb:
            words = [w for w in jb.cut(seg) if w.strip()]
        else:
            words = [ch for ch in seg if ch.strip()]
        for w in words:
            if not w.isascii() and len(w) > 5:
                for j in range(0, len(w), 5):      # rare over-long CJK run
                    toks.append(w[j:j + 5])
            else:
                toks.append(w)
    return toks


def pack_rows(toks, cap=5.8):
    """Greedy rows of at most `cap` ems of width (not glyph count:
    narrow latin glyphs should not force early breaks), breaking after
    punctuation, then rebalanced so no line ends on a single orphan
    glyph -- the `天`-alone-on-a-screen case from the field notes."""
    rows, cur, curw = [], "", 0.0
    for w in toks:
        is_punct = all(ch in PUNCT for ch in w)
        ww = 0.0 if is_punct else em_len(w)
        if cur and curw + ww > cap:
            rows.append(cur)
            cur, curw = "", 0.0
        cur += w
        curw += ww
        if is_punct or curw >= cap:
            rows.append(cur)
            cur, curw = "", 0.0
    if cur.strip():
        rows.append(cur)
    rows = [r for r in rows if r.strip()]
    i = len(rows) - 1
    while i > 0 and len(rows[i].strip()) == 1 and len(rows[i - 1]) > 2:
        prev = rows[i - 1]
        rows[i - 1], rows[i] = prev[:-1], prev[-1] + rows[i]
        i -= 1
    return rows or [""]


def render_rows(rows, style, size):
    """One alpha plane per row, all at a shared size, each centred in
    its own canvas so the renderer can pin them to fixed slots."""
    from PIL import ImageChops, ImageFilter
    spec = STYLE_FONTS.get(style, WENKAI)
    planes = []
    for text in rows:
        img = Image.new("L", (MAX_W + 24, CANVAS_H), 0)
        d = ImageDraw.Draw(img)
        f, sz = _fit_size(d, text, spec, size)
        w = d.textlength(text, font=f)
        d.text(((img.width - w) / 2, 8), text, font=f, fill=255)
        if style == 2:
            # Stroke body restored (field: type looked thin and small);
            # halo stays soft so it does not read as ghosting.
            core = img.filter(ImageFilter.MaxFilter(3))
            glow = core.filter(ImageFilter.GaussianBlur(1.5)).point(
                lambda v: int(v * 0.30))
            img = ImageChops.lighter(core, glow)
        bbox = img.getbbox() or (0, 0, 8, 8)
        planes.append(img.crop(bbox))
    return planes


def render_sub(sub, plate, size=20):
    """The artist/credit line as its own plane, optionally on a dim
    rounded plate (reference device)."""
    simg = Image.new("L", (MAX_W + 24, 72), 0)
    sd = ImageDraw.Draw(simg)
    f = _font(SANS_REG, size)
    spaced = " ".join(sub)
    w = sd.textlength(spaced, font=f)
    if w > MAX_W:
        spaced = sub
        w = sd.textlength(spaced, font=f)
    tx = (simg.width - w) / 2
    if plate:
        pad_x, pad_y = 10, 5
        sd.rounded_rectangle([tx - pad_x, 4 - pad_y, tx + w + pad_x,
                              4 + size + pad_y], radius=6, fill=PLATE_ALPHA)
    sd.text((tx, 4), spaced, font=f, fill=255)
    sb = simg.getbbox()
    if not sb:
        return None, 0, 0
    return simg.crop(sb), 0, 0


# Text width available to a row: the right 18% of the prism window
# belongs to the sprocket leak band, minus a breathing margin.
TEXT_W = PRISM_WIN_W - 2 * BORDER_W - 38  # 240, same safe area as MAX_W
# Row glyph size after the field-note shrink (~28% under the 108 px the
# first Super 8 bake used); auto-fit caps it per row length anyway.
ROW_BASE = 72
MIN_STEP = 0.35


def em_len(row):
    """Width of a row in em. CJK glyphs are ~1.0 em; latin letters and
    digits ~0.55; spaces ~0.3. Counting characters instead made a
    seven-letter English word shrink its whole card to 36 px, because
    the fitter assumed seven full-width glyphs."""
    total = 0.0
    for ch in row:
        if ch.isspace():
            total += 0.30
        elif ord(ch) < 0x2E80:
            total += 0.55
        else:
            total += 1.0
    return total


def build_spec(start, end, rows, style, color, kind=0, sub=None,
               accent=False):
    """One deck entry. `rows` is what a STEP shows; the layout (one or
    two pinned slots) and block_h come from the rows given, so a
    two-row card's first step must be built with rows=[first] but the
    SAME block_h/dy as its second step -- see specs_from_lrc, which
    builds both steps from one layout."""
    size = ROW_BASE * (1.15 if accent else 1.0)
    size = min(size, min(TEXT_W / max(0.5, em_len(r)) for r in rows))
    size = int(max(size, 30))
    planes = render_rows(rows, style, size)
    lead = max(6, size // 8)
    dy, y = [], 0
    for p in planes:
        dy.append(y)
        y += p.size[1] + lead
    block_h = max(1, y - lead)
    sub_plane, sdx, sdy = (None, 0, 0)
    if sub:
        sub_plane, sdx, sdy = render_sub(sub, plate=(kind != 0))
        sdy = block_h + 10
    return dict(start=start, end=end, kind=kind, color=color,
                layout=2 if len(planes) == 2 else 1, rows=len(planes),
                block_h=block_h, planes=planes, dy=dy,
                sub_plane=sub_plane, sub_dx=sdx, sub_dy=sdy,
                sub_text=sub or "", accent=accent)


def two_row_steps(row_texts, style, color, accent):
    """A card of up to two rows, as two steps that share one layout:
    step 0 shows row 0 pinned at the top slot, step 1 adds row 1 below
    it. Because both steps carry the same block_h and dy, row 0 never
    moves when row 1 arrives -- the jump the field notes describe."""
    planes = None
    layout = None
    specs = []
    full = build_spec(0, 0, row_texts, style, color, accent=accent)
    if len(row_texts) == 2:
        first = build_spec(0, 0, row_texts[:1], style, color, accent=accent)
        # reuse the full layout's geometry so row 0 sits at its slot
        first["layout"] = 2
        first["block_h"] = full["block_h"]
        first["dy"] = full["dy"][:1]
        first["rows"] = 1
        specs = [first, full]
    else:
        specs = [full]
    return specs


def _onset_map(onsets):
    """Sidecar entries keyed by rounded LRC line time."""
    m = {}
    for e in onsets or []:
        try:
            m[round(float(e.get("lrc")), 2)] = e
        except (TypeError, ValueError):
            continue
    return m


def _glyphs(s):
    """Character count with punctuation excluded (sidecar convention)."""
    return sum(1 for ch in s if ch not in PUNCT)


def specs_from_lrc(path, duration, keep=(), accents=(), onsets=None):
    entries = parse_lrc(path)
    omap = _onset_map(onsets)
    # Review P1 outro: no SUPER8_OUTRO hole -- the last lyric line runs
    # right up to the end-title vinyl, which covers the final 4 s and
    # fades to black over its last 2 s (engine side).
    tail = duration - 10.0 if entries else duration - SUPER8_OUTRO   # last 10 s = end vinyl
    specs = [build_spec(0.0, entries[0][0] if entries else 10.0,
                        ["詩歌舞街"], 0, 0, kind=1, sub="MY LITTLE AIRPORT")]
    for i, (t, text) in enumerate(entries):
        end = entries[i + 1][0] if i + 1 < len(entries) else tail
        usable = end - t
        gap = min(max(0.5, usable * 0.18), 1.5)   # pure-film pause
        span = usable - gap
        rows = pack_rows(tokenize(text, keep))
        cards = [rows[j:j + 2] for j in range(0, len(rows), 2)]
        steps = []
        step_row = []          # absolute row index each step reveals
        for ci, card in enumerate(cards):
            steps.extend(two_row_steps(card, 2, 0,
                                       any(a and a in text for a in accents)))
            base = ci * 2
            if len(card) == 2:
                step_row.extend([base, base + 1])
            else:
                step_row.append(base)
        ent = omap.get(round(t, 2))
        on = (ent or {}).get("onsets_smooth") or (ent or {}).get("onsets")
        use_on = bool(on) and ent.get("chars") == _glyphs(text) \
            and len(on) == _glyphs(text)
        if use_on:
            # Per-character onset timing: each step appears at the sung
            # onset of the glyph that starts its new row. No MIN_STEP
            # merging here -- the timing is real, only clamp monotonic
            # with a 0.18 s floor and keep the tail gap.
            offs, acc = [], 0
            for r in rows:
                offs.append(acc)
                acc += _glyphs(r)
            # End of the line: never cut the vocal (sidecar `last`),
            # but keep a tight-gap guard when the next line is close.
            ent_last = float(ent.get("last", end))
            tight = min(gap, 0.20)
            limit = min(end - tight, ent_last + 0.5)   # tighter tail after last vocal
            if limit < ent_last + 0.25:
                limit = min(end - 0.05, ent_last + 0.25)
            n = len(steps)
            for k, sp in enumerate(steps):
                r = min(step_row[k], len(offs) - 1)
                g = min(offs[r], len(on) - 1)
                sp["start"] = max(t, float(on[g]))

            def dwell_forward():
                for k in range(1, n):
                    cross = (step_row[k] // 2) != (step_row[k - 1] // 2)
                    need = 0.85 if cross else 0.22
                    if steps[k]["start"] < steps[k - 1]["start"] + need:
                        steps[k]["start"] = steps[k - 1]["start"] + need

            dwell_forward()
            # Last step needs >= 0.6 s: pull the whole run back if it
            # would overrun, then re-enforce dwell.
            over = steps[-1]["start"] - (limit - 0.6)
            if over > 0.0:
                for sp in steps:
                    sp["start"] -= over
                for sp in steps:
                    if sp["start"] < t:
                        sp["start"] = t
                dwell_forward()
            for k, sp in enumerate(steps):
                sp["end"] = steps[k + 1]["start"] if k + 1 < n else limit
            specs.extend(steps)
            continue
        if span / max(1, len(steps)) < MIN_STEP:
            steps = [s for s in steps if s["rows"] == s["layout"]] or steps
            if span / max(1, len(steps)) < MIN_STEP:
                steps = steps[::2] or steps
        step = span / len(steps)
        for k, sp in enumerate(steps):
            sp["start"] = t + k * step
            sp["end"] = t + (k + 1) * step
            specs.append(sp)
    specs.append(build_spec(tail, duration, ["詩歌舞街"],
                            0, 0, kind=2, sub="MY LITTLE AIRPORT"))
    return specs


def resolve_deck(lrc=None, duration=None, keep=(), accents=(),
                 onsets=None):
    """The one deck both renderers bake from.

    Returns (specs, label, duration). Each spec is a dict carrying one
    or two baked row planes plus the pinned-slot geometry; see
    build_spec. Nothing is fetched here or anywhere in these tools: the
    .lrc, the keep-together list and the accent list are supplied by the
    caller for their own recording.

    `duration` resolves as an explicit value (make_audio_partition.py
    --write-duration), else the .lrc's [length:] tag, else DURATION.
    """
    dur = duration or (lrc_duration(lrc) if lrc else None) or DURATION
    if not lrc:
        specs = [build_spec(s, e, [m], st, co, kind=k, sub=su)
                 for (s, e, m, su, st, co, _sp, k) in DEFAULT_CARDS]
        return specs, "default phrase deck", dur
    return (specs_from_lrc(lrc, dur, keep, accents, onsets=onsets),
            f"full-line deck from {os.path.basename(lrc)}", dur)


def load_list(path):
    """One phrase per line; blank lines and # comments ignored."""
    if not path or not os.path.exists(path):
        return []
    out = []
    for line in open(path, encoding="utf-8", errors="ignore"):
        line = line.strip()
        if line and not line.startswith("#"):
            out.append(line)
    return out
