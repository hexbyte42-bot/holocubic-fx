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
MAX_W = PRISM_WIN_W - 2 * BORDER_W - 20   # 258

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
        glow = core.filter(ImageFilter.GaussianBlur(2.2)).point(
            lambda v: int(v * 0.40))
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


def resolve_deck(lrc=None, duration=None):
    """The one deck both renderers bake from.

    Returns (cards, label, duration). `cards` is DEFAULT_CARDS -- a
    phrase grid spread evenly over the track, which is why it cannot
    match a real vocal -- or, with `lrc`, full lines carrying that
    file's timestamps. Nothing is fetched here or anywhere in these
    tools: the .lrc is supplied by the caller for their own recording,
    so the deck and the audio in the `audio` partition come from the
    same source.

    `duration` is the track length the deck is timed against, and it
    must be the length of the audio the firmware actually plays. It
    resolves as: an explicit value (make_audio_partition.py
    --write-duration), else the .lrc's own [length:] tag, else the
    DURATION constant. Getting it wrong is not cosmetic -- the app wraps
    its song position with `% DURATION` and the native renderer with
    fmod(), while the player loops on the real MP3 length, so a short
    value restarts the cards before the song ends and a long one leaves
    them stuck on the last card. It also clamps tap-seek in main.c.

    make_lyric_data.py (native main/lyric_data.h) and
    make_pocket_assets.py (PocketJS pocket/cards.ts) both call this, so
    the two lyric modes can never disagree about timing or length.
    """
    if not lrc:
        return list(DEFAULT_CARDS), "default phrase deck", duration or DURATION
    dur = duration or lrc_duration(lrc) or DURATION
    cards = cards_from_lrc(lrc, dur)
    return cards, f"full-line deck from {os.path.basename(lrc)}", dur


def cards_from_lrc(path, duration=None):
    """Parse a user-supplied .lrc into full-line cards."""
    if duration is None:
        duration = lrc_duration(path) or DURATION
    entries = []
    for line in open(path, encoding="utf-8", errors="ignore"):
        m = re.match(r"\[(\d+):(\d+(?:\.\d+)?)\](.*)", line.strip())
        if m:
            t = int(m.group(1)) * 60 + float(m.group(2))
            text = m.group(3).strip()
            if text:
                entries.append((t, text))
    entries.sort()
    # Both renderers pick the FIRST card whose [start, end) contains the
    # position (CARDS.find in app.tsx, the loop in lyric_draw), so
    # overlapping cards silently shadow each other. The end title is laid
    # over the last 8 s, and the final line used to run to the end of the
    # track -- which hid the title completely. Stop the last line where
    # the title begins; a line that starts inside that tail pushes the
    # title later rather than being cut to zero length.
    tail = min(max(duration - 8.0, entries[-1][0]),
               duration - SUPER8_OUTRO) if entries \
        else duration - SUPER8_OUTRO
    # Styles follow the reference device: the title cards set their
    # line in the bold marker face (style 0) with the artist credit on a
    # dim plate, and the sung lines in the thin handwriting face
    # (style 2) with its halo -- the look of the reference's phrase
    # cards. The reference is monochrome white throughout, so colour 0
    # everywhere; the amber accents the old deck alternated in are not
    # in the reference.
    cards = [(0.0, entries[0][0] if entries else 10.0,
              "詩歌舞街", "MY LITTLE AIRPORT", 0, 0, 1, 1)]
    for i, (t, text) in enumerate(entries):
        end = entries[i + 1][0] if i + 1 < len(entries) else tail
        usable = end - t
        # Strict pure-film pause after the line: only leak, burn and
        # scratches on screen, no glyphs. At least 0.5 s when the line
        # has room for it.
        gap = min(max(0.5, usable * 0.18), 1.5)
        span = usable - gap
        steps = [s for ph in chunk_phrases(text) for s in reveal_steps(ph)]
        # Never step faster than ~3 frames at 20 fps, or the reveal
        # reads as a flicker instead of karaoke: sample the cumulative
        # steps down evenly when a short line has many of them.
        max_steps = max(1, int(span // 0.30))
        if len(steps) > max_steps:
            if max_steps == 1:
                steps = [steps[-1]]
            else:
                idx = sorted({round(k * (len(steps) - 1) / (max_steps - 1))
                              for k in range(max_steps)})
                steps = [steps[j] for j in idx]
        step = span / len(steps)
        for k, s in enumerate(steps):
            cards.append((t + k * step, t + (k + 1) * step,
                          s, "", 2, 0, 1, 0))
    cards.append((tail, duration - SUPER8_OUTRO, "詩歌舞街",
                  "MY LITTLE AIRPORT", 0, 0, 1, 2))
    return cards
