#!/usr/bin/env python3
"""Convert plain-text phrases into a sherpa-onnx keyword-spotter keywords file.

Each output line is:  <bpe tokens> [:boost] [#threshold] @<PHRASE_WITH_UNDERSCORES>
The daemon maps the @label back to the lower-case phrase (underscores -> spaces).

Usage: text2keywords.py --bpe MODEL/bpe.model --in phrases.txt --out keywords.txt
       [--boost 1.5] [--threshold 0.25]
"""
import argparse
import sentencepiece as spm

ap = argparse.ArgumentParser()
ap.add_argument("--bpe", required=True)
ap.add_argument("--in", dest="inp", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--boost", type=float, default=None)
ap.add_argument("--threshold", type=float, default=None)
ap.add_argument("--hotwords", action="store_true", help="ASR hotwords format (no @label, no #threshold)")
a = ap.parse_args()

sp = spm.SentencePieceProcessor(model_file=a.bpe)
lines = []
for raw in open(a.inp, encoding="utf-8"):
    phrase = raw.strip()
    if not phrase or phrase.startswith("#"):
        continue
    up = phrase.upper()
    toks = " ".join(sp.encode(up, out_type=str))
    extra = ""
    if a.boost is not None:
        extra += f" :{a.boost}"
    if a.threshold is not None:
        extra += f" #{a.threshold}"
    if a.hotwords:
        lines.append(f"{toks}" + (f" :{a.boost}" if a.boost is not None else ""))
    else:
        lines.append(f"{toks}{extra} @{up.replace(' ', '_')}")
open(a.out, "w", encoding="utf-8").write("\n".join(lines) + "\n")
print(f"wrote {len(lines)} keywords to {a.out}")
