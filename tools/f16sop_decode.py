#!/usr/bin/env python3
"""Host decoder/evaluator for the vendor F16SOP instruction bodies (PowerVR Rogue, DDK 1.13).

Scope
-----
This tool reads F16SOP groups/bodies that were captured from the vendor GLES driver (lane vendor6 /
lane sopblend).  It does not build, run or talk to anything; it has no imports outside the Python
standard library.

What it does
------------
* parses the instruction-group header and classifies the group (main / bitwise / control, phase,
  word count, ext header, end bit);
* classifies the phase-0 instruction as `sngl` + `sngl_op = f16sop` (opcode byte 0x94);
* selects the `sop` (11 bytes with opcode, 10-byte body), `mad` (14 bytes, 13-byte body) or the
  special 7-byte `f16` form and checks the documented selector (instruction byte 4, bit 2);
* extracts the fields that the lane reports solved and lists every byte/bit range that is not;
* evaluates a corpus: per-body rows, a field-assignment matrix, the observed domains of the
  unresolved bytes, and a K1 percentage under an explicit, documented fit rule.

It makes no claim about hardware behaviour.  A field is only called solved when a local lane note
or the public ISA lists it; every other bit is reported as unknown, never guessed.

Corpus formats
--------------
1. Text, one body/instruction/group per line.  `#` starts a comment.  Accepted shapes:
       tag <hex>                     tag and whitespace-separated hex
       tag|<hex>                     tag and pipe-separated hex
       tag body=<hex>                body only (10, 13 or 6 bytes)
       tag instr=<hex>               instruction including opcode 0x94
       tag group=<hex>               complete group including the instruction-group header
   Without a prefix the tool decides by length and the 0x94 first byte.
2. JSON Lines.  Required: "tag", "body" or "instr" or "group" (hex).  Optional: "form"
   (sop|mad|f16), "source" and "slots" (a mapping a..h -> slot name such as "S0" or "S0.E1",
   used to test the operand enum when the capture decoder supplied it).
3. Raw dumps: `--dump FILE[@OFFSET]` walks one header chain from OFFSET.  `--auto-scan` searches
   for the best chain that contains at least one F16SOP group and ends with the end bit.

Fit rule (used for K1)
----------------------
`fit_envelope`: the body has the form's length, opcode 0x94, phase 0 (`oporg = 0`), the selector
bit agrees with the form, and every *solved* field is inside its documented domain.

`fit_assignment`: additionally, (a) the form is `sop` (the `mad` and `f16` bodies have no solved
field assignment), (b) no operand code is one of the known aliases {2, 7, 9}, and (c) every
still-unexplained slice that varies between bodies is absent (a slice that is constant over the
whole corpus is recorded as an observed constant, which the project's own rule allows to name).
Bodies with all three conditions are "explained by one field assignment".  This is deliberately
strict: it answers "can an encoder be written from this field map", not "does the group layout
parse".

Usage
-----
    python3 tools/f16sop_decode.py --selftest
    python3 tools/f16sop_decode.py --bodies corpus.txt --markdown
    python3 tools/f16sop_decode.py --corpus results/vendor6/out2 --auto-scan
    python3 tools/f16sop_decode.py --dump code.fs@0x1c0 --json
"""

import argparse
import collections
import json
import os
import sys

# ---------------------------------------------------------------------------------------------
# Constants measured / cited in lanes/vendor6.md §1 and lanes/sopblend.md rounds 1-3.
# ---------------------------------------------------------------------------------------------

OPCODE = 0x94          # main_op sngl (100) | ext0 (1) | sngl_op f16sop (0100)
MAIN_OP_SNGL = 0b100
SNGL_OP_F16SOP = 0b0100

# Instruction length in bytes, opcode included.  Body length is one less.
FORM_LEN = {"sop": 11, "mad": 14, "f16": 7}
BODY_LEN = {k: v - 1 for k, v in FORM_LEN.items()}

# Real sample from lanes/vendor6.md §1 ("form f16: 94 99 99 05 00 40 40", RG16F output).
F16_SAMPLE = bytes.fromhex("94 99 99 05 00 40 40")

# Operand nibble codes the lane saw: 2,3,4,7 registers; 8..11 = S0.E0..E3; 9 also a constant;
# 12 only in e..h.  The aliases are the unresolved part of the enum, not a guess.
KNOWN_CODES = frozenset([2, 3, 4, 7, 8, 9, 10, 11, 12])
ALIAS_CODES = {2: "S0-plain / S1", 7: "S4 / S5", 9: "S0.E1 / constant"}

# Abs flag bits named by the lane: body[8] bits 4/5 for a,b and 0/1 for e,f.
ABS_MASK = 0x33

# Body-relative offsets of the solved nibbles.  `a..d` feed the first product, `e..h` the second.
OPERAND_OFFSETS = {
    "sop": (("b", 0, 4), ("a", 0, 0), ("d", 1, 4), ("c", 1, 0),
            ("f", 5, 4), ("e", 5, 0), ("h", 6, 4), ("g", 6, 0)),
    # The mad form's nibble positions are reported by lane sopblend round 2 (head/tail swap between
    # "src*dst" and "src+dst"), but not as a solved operand assignment.
    "mad_observed": (("?", 0, 4), ("?", 0, 0), ("?", 1, 4), ("?", 1, 0),
                     ("?", 5, 4), ("?", 5, 0), ("?", 6, 4), ("?", 6, 0),
                     ("?", 10, 4), ("?", 10, 0), ("?", 11, 4), ("?", 11, 0)),
}

SOP_OPERANDS = "abcdefgh"


# ---------------------------------------------------------------------------------------------
# Instruction-group header (pco_isa.py:1099-1120 for the instruction bit set; the group header is
# the measured igrp header used by tools/pco-scan/pco_scan.py:23-55).
# ---------------------------------------------------------------------------------------------

def parse_header(data, off):
    """Return (header dict, header size) or (None, 0)."""
    if off + 2 > len(data):
        return None, 0
    da = data[off] >> 4
    words = (data[off] & 0x0F) or 16
    ext = (data[off + 1] >> 7) & 1
    h = {
        "da": da,
        "words": words,
        "total": words * 2,
        "ext": bool(ext),
        "oporg": (data[off + 1] >> 4) & 7,
        "olchk": (data[off + 1] >> 3) & 1,
        "w1p": (data[off + 1] >> 2) & 1,
        "w0p": (data[off + 1] >> 1) & 1,
        "cc": data[off + 1] & 1,
        "end": False,
        "rpt": 1,
        "alutype": 0,
    }
    size = 2
    if ext:
        if off + 3 > len(data):
            return None, 0
        b2 = data[off + 2]
        h.update({
            "end": bool(b2 >> 7),
            "alutype": (b2 >> 5) & 3,
            "rsvd": (b2 >> 4) & 1,
            "atom": (b2 >> 3) & 1,
            "rpt": ((b2 >> 1) & 3) + 1,
            "ccext": b2 & 1,
        })
        size = 3
    if h["total"] < size + 1:
        return None, 0
    return h, size


def group_kind(h):
    """Main, bitwise or control; only main is an F16SOP carrier."""
    if not h["ext"]:
        return "main"
    at = h.get("alutype", 0)
    if at == 0:
        return "main"
    if at == 2:
        return "bitwise"
    if at == 3:
        return "control"
    return "unknown"


def scan_chain(data, start, max_groups=128):
    """Walk one header chain from `start`.  Return list of (off, hdr, size) or None."""
    out = []
    off = start
    while off + 2 <= len(data) and len(out) < max_groups:
        h, hs = parse_header(data, off)
        if h is None:
            return None
        if off + h["total"] > len(data):
            return None
        out.append((off, h, hs))
        if h["end"]:
            return out
        off += h["total"]
    return None


def find_f16sop_chains(data, max_scan=None):
    """All non-overlapping header chains that contain >= 1 F16SOP group."""
    limit = len(data) if max_scan is None else min(len(data), max_scan)
    found = []
    off = 0
    while off + 2 <= limit:
        chain = scan_chain(data, off)
        if chain:
            sops = []
            for goff, h, hs in chain:
                if group_kind(h) != "main":
                    continue
                if goff + hs >= len(data):
                    continue
                if data[goff + hs] == OPCODE:
                    sops.append((goff, h, hs))
            if sops:
                found.append((off, chain, sops))
                off += sum(h["total"] for _, h, _ in chain)
                continue
        off += 1
    return found


# ---------------------------------------------------------------------------------------------
# Body decode
# ---------------------------------------------------------------------------------------------

def form_of(instr):
    """Select the form for an instruction that starts with 0x94."""
    if instr[:7] == F16_SAMPLE:
        return "f16"
    if len(instr) > 4 and ((instr[4] >> 2) & 1):
        return "mad"
    return "sop"


def classify_group(data, off, h, hs):
    """Return the group classification and, if it is F16SOP, the instruction bytes."""
    ins = data[off + hs:off + h["total"]]
    rec = {
        "kind": group_kind(h),
        "phase": h["oporg"],
        "words": h["words"],
        "total_bytes": h["total"],
        "header_bytes": hs,
        "ext": h["ext"],
        "olchk": h["olchk"],
        "w0p": h["w0p"],
        "w1p": h["w1p"],
        "end": h["end"],
        "rpt": h["rpt"],
        "opcode": ins[0] if ins else None,
        "f16sop": False,
    }
    if rec["kind"] == "main" and ins and ins[0] == OPCODE:
        rec["f16sop"] = True
        rec["form"] = form_of(ins)
        rec["instr_len"] = FORM_LEN[rec["form"]]
        rec["instruction"] = ins[:rec["instr_len"]]
        rec["length_ok"] = len(ins) >= rec["instr_len"]
    else:
        rec["form"] = None
        rec["instruction"] = ins[:1]
        rec["length_ok"] = None
    return rec


def _nibble(b, hi):
    return (b >> 4) & 0xF if hi else b & 0xF


def decode_body(body, form):
    """Decode one body (opcode excluded).  Unknown bytes stay unknown; they are not guessed."""
    body = bytes(body)
    rec = {
        "form": form,
        "body_len": len(body),
        "body_hex": body.hex(),
        "solved": {},
        "observed": {},
        "unknown": {},
        "checks": [],
        "fit_envelope": False,
        "envelope_reasons": [],
        "assignment_blockers": [],
    }

    def check(name, ok, detail=""):
        rec["checks"].append({"name": name, "ok": bool(ok), "detail": detail})
        if not ok:
            rec["envelope_reasons"].append(name + (": " + detail if detail else ""))

    check("length", len(body) == BODY_LEN[form],
          "%d bytes, %s wants %d" % (len(body), form, BODY_LEN[form]))

    if form == "sop" and len(body) >= 10:
        b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = body[:10]
        solved = {
            "a": b0 & 0xF, "b": (b0 >> 4) & 0xF,
            "c": b1 & 0xF, "d": (b1 >> 4) & 0xF,
            "e": b5 & 0xF, "f": (b5 >> 4) & 0xF,
            "g": b6 & 0xF, "h": (b6 >> 4) & 0xF,
            "jop": b3 & 3,
            "clamp": (b2 >> 4) & 1,
            "oneminus": b2 & 0x03,
            "neg": b7 & 0x03,
            "abs": b8,
        }
        rec["solved"] = solved
        rec["observed"] = {
            "B4": b4,
            "B9": b9,
            "B2[3:2]": (b2 >> 2) & 3,
            "B2[7:5]": (b2 >> 5) & 7,
            "B3[7:3]": (b3 >> 3) & 0x1F,
            "B7[7:2]": (b7 >> 2) & 0x3F,
        }
        rec["unknown"] = {
            "B2[3:2]": "2 bits: round 1 saw body[2]&15 as ONEMINUS, round 3 only bits 0/1",
            "B2[7:5]": "3 bits, not assigned (lane sopblend round 3)",
            "B3[7:3]": "bits 7:3, not assigned; bit 2 is the form selector",
            "B4": "whole byte, observed 0xc0..0xdf (lane vendor6/sopblend)",
            "B7[7:2]": "6 bits: round 1 saw body[7]&15 as NEG, round 3 only bits 0/1",
            "B9": "output-select / rfmt candidate (lane sopblend round 3), not assigned",
        }
        check("jop", solved["jop"] <= 3, str(solved["jop"]))
        check("clamp", solved["clamp"] in (0, 1), str(solved["clamp"]))
        check("abs-mask", (solved["abs"] & ~ABS_MASK) == 0,
              "0x%02x outside 0x%02x" % (solved["abs"], ABS_MASK))
        rec["observed"]["abs_mask"] = solved["abs"] & ABS_MASK
        for name in SOP_OPERANDS:
            code = solved[name]
            rec["observed"].setdefault("operand_codes", {})[name] = code
            if code not in KNOWN_CODES:
                rec["assignment_blockers"].append(
                    "operand-code-unseen:%s=%d" % (name, code))
            if code in ALIAS_CODES:
                rec["assignment_blockers"].append(
                    "operand-code-alias:%s=%d (%s)" % (name, code, ALIAS_CODES[code]))
            if code == 12 and name in "abcd":
                rec["assignment_blockers"].append(
                    "operand-code-12-outside-efgh:%s" % name)
        # The form bit is body[3] bit 2 for the sop form.
        check("selector", ((body[3] >> 2) & 1) == 0, "body[3] bit 2 = %d" % ((body[3] >> 2) & 1))

    elif form == "mad" and len(body) >= 13:
        # Only the nibble groups reported by lane sopblend round 2; not a solved field map.
        obs = {}
        for label, off in (("head0", 0), ("head1", 1), ("other0", 5), ("other1", 6),
                           ("tail0", 10), ("tail1", 11)):
            obs[label] = "%02x" % body[off]
        rec["observed"] = obs
        rec["observed"]["selector"] = (body[3] >> 2) & 1
        rec["unknown"] = {
            "all-but-selector": "13-byte mad/U8 form has no solved field assignment",
        }
        check("selector", ((body[3] >> 2) & 1) == 1, "body[3] bit 2 = %d" % ((body[3] >> 2) & 1))
        rec["assignment_blockers"].append("form-mad-unassigned")

    elif form == "f16" and len(body) >= 6:
        rec["unknown"] = {"all": "7-byte f16 form (RG16F sample) has no solved field map"}
        rec["observed"] = {"B0": "%02x" % body[0], "B1": "%02x" % body[1],
                           "B2": "%02x" % body[2], "B3": "%02x" % body[3],
                           "B4": "%02x" % body[4], "B5": "%02x" % body[5]}
        rec["assignment_blockers"].append("form-f16-unassigned")

    else:
        rec["envelope_reasons"].append("short-body")

    rec["fit_envelope"] = not rec["envelope_reasons"]
    return rec


def decode_body_only(tag, raw, source="", form=None):
    raw = bytes(raw)
    if form is None:
        if len(raw) in BODY_LEN.values():
            form = [k for k, v in BODY_LEN.items() if v == len(raw)][0]
        else:
            form = "sop"
    rec = {
        "tag": tag,
        "source": source,
        "raw_len": len(raw),
        "raw_hex": raw.hex(),
        "input": "body",
        "group": None,
        "form": form,
        "slots": None,
    }
    rec.update(decode_body(raw, form))
    rec["body_hex"] = raw.hex()
    return rec


def decode_bytes(tag, raw, source="", form_hint=None, slots=None):
    """Decode one hex blob: complete group, instruction (with opcode) or body."""
    raw = bytes(raw)
    if form_hint and len(raw) == BODY_LEN.get(form_hint):
        rec = decode_body_only(tag, raw, source, form_hint)
        rec["slots"] = slots
        return rec
    rec = {
        "tag": tag,
        "source": source,
        "raw_len": len(raw),
        "raw_hex": raw.hex(),
        "input": "body",
        "group": None,
        "form": form_hint,
        "slots": slots,
    }
    if len(raw) >= 2:
        h, hs = parse_header(raw, 0)
        if h and h["total"] == len(raw) and len(raw) > hs and raw[hs] == OPCODE:
            rec["input"] = "group"
            g = classify_group(raw, 0, h, hs)
            rec["group"] = g
            rec["form"] = g.get("form")
            instr = g.get("instruction") or b""
            body = instr[1:]
            dec = decode_body(body, rec["form"])
            dec["group_checks"] = [
                {"name": "header-length", "ok": True, "detail": "%d" % h["total"]},
                {"name": "oporg", "ok": h["oporg"] == 0, "detail": str(h["oporg"])},
                {"name": "instr-fits-group", "ok": len(raw) >= hs + FORM_LEN[rec["form"]], "detail": ""},
            ]
            if h["oporg"] != 0:
                dec["envelope_reasons"].append("group-oporg-%d" % h["oporg"])
            if len(raw) < hs + FORM_LEN[rec["form"]]:
                dec["envelope_reasons"].append("instruction-exceeds-group")
            dec["fit_envelope"] = not dec["envelope_reasons"]
            rec.update(dec)
            rec["raw_hex"] = raw.hex()
            rec["body_hex"] = body.hex()
            return rec
    if raw[:1] == bytes([OPCODE]):
        rec["input"] = "instr"
        form = form_hint or form_of(raw)
        rec["form"] = form
        body = raw[1:1 + BODY_LEN[form]]
        rec.update(decode_body(body, form))
        return rec
    # body only
    if form_hint:
        form = form_hint
    elif len(raw) in BODY_LEN.values():
        form = [k for k, v in BODY_LEN.items() if v == len(raw)][0]
    else:
        form = "sop"
    rec["form"] = form
    rec.update(decode_body(raw, form))
    return rec


# ---------------------------------------------------------------------------------------------
# Corpus readers
# ---------------------------------------------------------------------------------------------

def _clean_hex(s):
    s = s.strip().replace("0x", "").replace(" ", "").replace(",", "")
    try:
        return bytes.fromhex(s)
    except ValueError:
        return None


def read_text_corpus(path):
    out = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            tag = "line%d" % lineno
            form = None
            fields = {}
            if "|" in line:
                parts = [p.strip() for p in line.split("|")]
                tag = parts[0]
                rest = parts[1:]
            else:
                parts = line.split(None, 1)
                if len(parts) == 2:
                    tag, rest = parts[0], [parts[1]]
                else:
                    rest = [line]
            hexpart = ""
            for item in rest:
                low = item.lower()
                if low.startswith("form="):
                    form = low.split("=", 1)[1]
                elif low.startswith("body="):
                    fields["body"] = item.split("=", 1)[1]
                elif low.startswith("instr="):
                    fields["instr"] = item.split("=", 1)[1]
                elif low.startswith("group="):
                    fields["group"] = item.split("=", 1)[1]
                else:
                    hexpart = item
            if not hexpart and not fields:
                continue
            if "group" in fields:
                raw = _clean_hex(fields["group"])
            elif "instr" in fields:
                raw = _clean_hex(fields["instr"])
            elif "body" in fields:
                raw = _clean_hex(fields["body"])
                if raw is not None:
                    out.append(decode_body_only(tag, raw, path, form))
                    continue
            else:
                raw = _clean_hex(hexpart)
            if raw is None:
                continue
            out.append(decode_bytes(tag, raw, path, form))
    return out


def read_jsonl_corpus(path):
    out = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            tag = str(obj.get("tag", "line%d" % lineno))
            form = obj.get("form")
            slots = obj.get("slots")
            raw = None
            kind = None
            for key in ("group", "instr", "body"):
                if key in obj and isinstance(obj[key], str):
                    raw = _clean_hex(obj[key])
                    kind = key
                    break
            if raw is None:
                continue
            if kind == "body":
                rec = decode_body_only(tag, raw, path, form)
                rec["slots"] = slots
            else:
                rec = decode_bytes(tag, raw, path, form, slots)
            out.append(rec)
    return out


def scan_dump(path, offset=0, auto=False):
    data = open(path, "rb").read()
    recs = []
    chains = []
    if auto:
        chains = find_f16sop_chains(data)
    else:
        chain = scan_chain(data, offset)
        if chain:
            chains = [(offset, chain, [(o, h, hs) for o, h, hs in chain
                                       if group_kind(h) == "main"
                                       and o + hs < len(data) and data[o + hs] == OPCODE])]
    for base, chain, sops in chains:
        for goff, h, hs in chain:
            if group_kind(h) != "main" or goff + hs >= len(data) or data[goff + hs] != OPCODE:
                continue
            g = classify_group(data, goff, h, hs)
            rec = decode_bytes("%s@%d" % (os.path.basename(path), goff),
                               data[goff:goff + h["total"]],
                               "%s+0x%x" % (path, goff), None)
            rec["dump"] = path
            rec["offset"] = goff
            rec["chain_base"] = base
            recs.append(rec)
    return recs, len(chains)


def collect_corpus(paths, auto=False):
    recs = []
    notes = []
    for path in paths:
        if os.path.isdir(path):
            for root, _, files in os.walk(path):
                for name in sorted(files):
                    p = os.path.join(root, name)
                    low = name.lower()
                    if low.endswith((".jsonl", ".json")):
                        recs.extend(read_jsonl_corpus(p))
                    elif low.endswith((".txt", ".md", ".csv", ".tsv", ".hex")):
                        recs.extend(read_text_corpus(p))
                    else:
                        rs, n = scan_dump(p, auto=auto)
                        if n:
                            notes.append("%s: %d chain(s), %d F16SOP group(s)" % (p, n, len(rs)))
                            recs.extend(rs)
            continue
        low = path.lower()
        if low.endswith((".jsonl", ".json")):
            recs.extend(read_jsonl_corpus(path))
        elif low.endswith((".txt", ".md", ".csv", ".tsv", ".hex")):
            recs.extend(read_text_corpus(path))
        else:
            rs, n = scan_dump(path, auto=auto)
            notes.append("%s: %d chain(s), %d F16SOP group(s)" % (path, n, len(rs)))
            recs.extend(rs)
    return recs, notes


# ---------------------------------------------------------------------------------------------
# Evaluation
# ---------------------------------------------------------------------------------------------

def evaluate(recs, expected=0, corpus_note="", census=None):
    total = len(recs)
    forms = collections.Counter(r.get("form") for r in recs)
    envelope_ok = sum(1 for r in recs if r.get("fit_envelope"))
    all_codes = collections.Counter()
    code_by_pos = {p: collections.Counter() for p in SOP_OPERANDS}
    alias_bodies = 0
    unseen_codes = collections.Counter()
    jop = collections.Counter()
    clamp = collections.Counter()
    neg = collections.Counter()
    oneminus = collections.Counter()
    absv = collections.Counter()
    b4 = collections.Counter()
    b9 = collections.Counter()
    b2hi = collections.Counter()
    b2mid = collections.Counter()
    b3hi = collections.Counter()
    b7hi = collections.Counter()
    mad_tail = collections.Counter()
    row_blockers = collections.Counter()

    for r in recs:
        sol = r.get("solved") or {}
        if r.get("form") == "sop" and sol:
            for p in SOP_OPERANDS:
                c = sol.get(p)
                if c is None:
                    continue
                code_by_pos[p][c] += 1
                all_codes[c] += 1
                if c not in KNOWN_CODES:
                    unseen_codes[c] += 1
            if any(sol.get(p) in ALIAS_CODES for p in SOP_OPERANDS):
                alias_bodies += 1
            jop[sol.get("jop")] += 1
            clamp[sol.get("clamp")] += 1
            neg[sol.get("neg", 0)] += 1
            oneminus[sol.get("oneminus", 0)] += 1
            absv[sol.get("abs", 0)] += 1
        obs = r.get("observed") or {}
        if r.get("form") == "sop":
            if "B4" in obs:
                b4[obs["B4"]] += 1
            if "B9" in obs:
                b9[obs["B9"]] += 1
            if "B2[3:2]" in obs:
                b2mid[obs["B2[3:2]"]] += 1
            if "B2[7:5]" in obs:
                b2hi[obs["B2[7:5]"]] += 1
            if "B3[7:3]" in obs:
                b3hi[obs["B3[7:3]"]] += 1
            if "B7[7:2]" in obs:
                b7hi[obs["B7[7:2]"]] += 1
        if r.get("form") == "mad" and "tail0" in obs:
            mad_tail[(obs.get("tail0"), obs.get("tail1"))] += 1
        for b in r.get("assignment_blockers") or []:
            row_blockers[b.split(":", 1)[0]] += 1

    # Corpus-level constants: an unexplained slice that is constant over every body may be named
    # as an observed constant (project rule, docs/PLAN.md:693).  A slice that varies is a blocker.
    def fixed(counter):
        return len(counter) == 1

    const = {
        "B2[3:2]": fixed(b2mid),
        "B2[7:5]": fixed(b2hi),
        "B3[7:3]": fixed(b3hi),
        "B4": fixed(b4),
        "B7[7:2]": fixed(b7hi),
        "B9": fixed(b9),
    }
    global_blockers = [k for k, v in const.items() if not v]

    assignment_ok = 0
    enum_ok = 0
    assignment_reasons = collections.Counter()
    rows = []
    for r in recs:
        sol = r.get("solved") or {}
        blockers = list(r.get("assignment_blockers") or [])
        if r.get("form") != "sop":
            blockers.append("form-%s-unassigned" % r.get("form"))
        if not r.get("fit_envelope"):
            blockers.append("envelope")
        enum_blockers = [b for b in blockers
                         if b.startswith("operand-code-") or b.startswith("form-") or b == "envelope"]
        if not enum_blockers:
            enum_ok += 1
        for k in global_blockers:
            blockers.append("global-%s-varies" % k)
        ok = not blockers
        if ok:
            assignment_ok += 1
        for b in blockers:
            assignment_reasons[b.split(":", 1)[0]] += 1
        rows.append({
            "tag": r.get("tag"),
            "source": r.get("source"),
            "form": r.get("form"),
            "input": r.get("input"),
            "body_len": r.get("body_len"),
            "body_hex": r.get("body_hex"),
            "group": (("%s/p%d/olchk%d/w0p%d/w1p%d" % (
                r["group"].get("kind"), r["group"].get("phase"), r["group"].get("olchk"),
                r["group"].get("w0p"), r["group"].get("w1p")))
                if r.get("group") else None),
            "opcode": (r.get("group") or {}).get("opcode") if r.get("group") else 0x94,
            "jop": sol.get("jop"),
            "clamp": sol.get("clamp"),
            "neg": sol.get("neg"),
            "oneminus": sol.get("oneminus"),
            "abs": sol.get("abs"),
            "codes": {p: sol.get(p) for p in SOP_OPERANDS} if sol else None,
            "B4": (r.get("observed") or {}).get("B4") if r.get("form") == "sop" else None,
            "B9": (r.get("observed") or {}).get("B9") if r.get("form") == "sop" else None,
            "fit_envelope": bool(r.get("fit_envelope")),
            "fit_operand_enum": not enum_blockers,
            "fit_assignment": ok,
            "unexplained": sorted((r.get("unknown") or {}).keys()),
            "blockers": sorted(set(blockers)),
        })

    # Operand-enum fit when the capture path supplied source-slot labels.
    slot_rows = [r for r in recs if r.get("slots")]
    enum_conflicts = []
    enum_pairs = collections.defaultdict(set)
    for r in slot_rows:
        sol = r.get("solved") or {}
        for p in SOP_OPERANDS:
            if p in r["slots"] and p in sol:
                enum_pairs[(p, sol[p])].add(str(r["slots"][p]))
    for (p, code), slots in sorted(enum_pairs.items()):
        if len(slots) > 1:
            enum_conflicts.append({"position": p, "code": code, "slots": sorted(slots)})

    pct_env = (100.0 * envelope_ok / total) if total else None
    pct_asg = (100.0 * assignment_ok / total) if total else None

    census_res = None
    if census:
        ctotal = sum(census.values())
        cap = census.get("sop", 0)
        cmax = (100.0 * cap / ctotal) if ctotal else None
        census_res = {
            "counts": dict(sorted(census.items())),
            "total": ctotal,
            "assignable_forms": ["sop"],
            "max_assignment_pct": cmax,
            "non_assignable": ctotal - cap,
            "k1_upper_bound": (
                "FAIL: at most %.1f%% of %d bodies can fit one assignment because %d are in a form "
                "with no field map" % (cmax, ctotal, ctotal - cap)
                if cmax is not None and cmax < 95.0 else
                "not excluded by the census alone (ceiling %.1f%%)" % cmax
                if cmax is not None else "no census"),
        }

    if total == 0:
        k1 = "NOT EVALUATED: no F16SOP bodies in the corpus"
        verdict = "NOT CLEARED"
    elif expected and total < expected:
        k1 = ("NOT EVALUATED: %d of %d expected bodies parsed; K1 needs the complete corpus"
              % (total, expected))
        verdict = "NOT CLEARED"
    elif pct_asg >= 95.0:
        k1 = "CLEARED: %.1f%% of %d bodies fit one field assignment" % (pct_asg, total)
        verdict = "PASS"
    else:
        k1 = "FAILED: %.1f%% of %d bodies fit one field assignment (<95%%)" % (pct_asg, total)
        verdict = "FAIL"

    def hexdom(counter):
        return {"0x%02x" % k: v for k, v in sorted(counter.items()) if k is not None}

    def hexsmall(counter):
        return {"0x%x" % k: v for k, v in sorted(counter.items()) if k is not None}

    result = {
        "corpus_note": corpus_note,
        "expected_bodies": expected,
        "total_bodies": total,
        "forms": dict(forms),
        "envelope_fit": envelope_ok,
        "envelope_pct": pct_env,
        "assignment_fit": assignment_ok,
        "assignment_pct": pct_asg,
        "operand_enum_fit": enum_ok,
        "operand_enum_pct": (100.0 * enum_ok / total) if total else None,
        "k1": k1,
        "k1_verdict": verdict,
        "census": census_res,
        "alias_bodies": alias_bodies,
        "unseen_codes": dict(sorted(unseen_codes.items())),
        "code_usage": dict(sorted(all_codes.items())),
        "code_by_position": {p: dict(sorted(c.items())) for p, c in code_by_pos.items()},
        "jop": dict(sorted(jop.items(), key=lambda kv: (kv[0] is None, kv[0]))),
        "clamp": dict(sorted(clamp.items(), key=lambda kv: (kv[0] is None, kv[0]))),
        "neg": hexsmall(neg),
        "oneminus": hexsmall(oneminus),
        "abs": hexdom(absv),
        "B4": hexdom(b4),
        "B9": hexdom(b9),
        "B2_mid": hexsmall(b2mid),
        "B2_high": hexsmall(b2hi),
        "B3_high": hexsmall(b3hi),
        "B7_high": hexsmall(b7hi),
        "mad_tail": {"%s%s" % k: v for k, v in mad_tail.items()},
        "observed_constants": const,
        "global_blockers": global_blockers,
        "blocker_counts": dict(row_blockers),
        "rows": rows,
        "enum_conflicts": enum_conflicts if slot_rows else None,
        "slot_bodies": len(slot_rows),
    }
    return result


# ---------------------------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------------------------

FIELD_MATRIX = [
    # (location, bits, label, status, evidence)
    ("group header B0", "[7:4]", "`da` (lane vendor6 calls it the header size; pco_isa names it `da`)", "solved",
     "lanes/vendor6.md:23; pco_isa.py:201,222"),
    ("group header B0", "[3:0]", "word count (0 = 16), name `length`", "solved",
     "pco_isa.py:202,223; pco_scan.py:23-55"),
    ("group header B1", "[7]", "ext header follows", "solved", "pco_scan.py:23-55"),
    ("group header B1", "[6:4]", "oporg (phase); F16SOP uses 0", "solved", "lanes/vendor6.md §1"),
    ("group header B1", "[3]", "olchk", "solved", "lanes/vendor6.md §1"),
    ("group header B1", "[2:1]", "w1p, w0p destination write enables", "solved", "lanes/vendor6.md §1"),
    ("group header B2 (ext)", "[7]", "end", "solved", "lanes/vendor6.md §1"),
    ("opcode", "whole", "0x94 = main_op sngl + ext0=1 + sngl_op 0b0100 (f16sop)", "solved",
     "pco_isa.py:923-938"),
    ("instruction byte 4 / body B3", "[2]", "form selector: 0 = sop (11 B), 1 = mad (14 B)", "solved",
     "lanes/vendor6.md §1, 482 sop + 54 mad + 1 f16"),
    ("sop body B0", "[3:0]", "a operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B0", "[7:4]", "b operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B1", "[3:0]", "c operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B1", "[7:4]", "d operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B2", "[1:0]", ".ONEMINUS flags (round 3: two operand positions)", "solved",
     "lanes/sopblend.md round 3"),
    ("sop body B2", "[3:2]", "not assigned; round 1 read body[2]&15 as ONEMINUS", "unknown",
     "lanes/sopblend.md rounds 1 and 3 disagree on the width"),
    ("sop body B2", "[4]", ".CLAMP", "solved", "lanes/sopblend.md rounds 1-3"),
    ("sop body B2", "[7:5]", "not assigned", "unknown", "lane sopblend round 3"),
    ("sop body B3", "[1:0]", "jOp (0 add, 1 sub, 2 min, 3 max)", "solved",
     "lanes/sopblend.md rounds 1-3"),
    ("sop body B3", "[7:3]", "not assigned (bit 2 is the form selector)", "unknown",
     "lane sopblend round 3, f37c3be sop_fields rest"),
    ("sop body B4", "[7:0]", "not assigned; observed 0xc0..0xdf", "unknown",
     "lanes/sopblend.md:40"),
    ("sop body B5", "[3:0]", "e operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B5", "[7:4]", "f operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B6", "[3:0]", "g operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B6", "[7:4]", "h operand code", "solved", "lanes/sopblend.md round 3"),
    ("sop body B7", "[1:0]", ".NEG flags (round 3: two operand positions)", "solved",
     "lanes/sopblend.md round 3"),
    ("sop body B7", "[7:2]", "not assigned; round 1 read body[7]&15 as NEG", "unknown",
     "lanes/sopblend.md rounds 1 and 3 disagree on the width"),
    ("sop body B8", "[5:4]=a,b and [1:0]=e,f", ".ABS flags", "solved",
     "lanes/sopblend.md round 3, ABS_MASK 0x33"),
    ("sop body B8", "[7:6],[3:2]", "not assigned / not observed", "unknown",
     "lane sopblend round 3"),
    ("sop body B9", "[7:0]", "output select / rfmt candidate, not assigned", "unknown",
     "lanes/sopblend.md round 3"),
    ("mad body", "all but selector", "13-byte mad/U8 form has no solved field assignment", "unknown",
     "lanes/sopblend.md round 2, lanes/vendor6.md §1"),
    ("f16 body", "all", "7-byte form (RG16F), selector not known", "unknown",
     "lanes/vendor6.md §1, one sample 94 99 99 05 00 40 40"),
]


def render_markdown(result, max_rows=200):
    L = []
    add = L.append
    add("# F16SOP host decode (D4) — evaluator output")
    add("")
    add("Generated by `tools/f16sop_decode.py` (Python 3 standard library only).")
    add("No build, no test, no phone, no hardware claim.")
    add("")
    if result.get("corpus_note"):
        add("Corpus: %s" % result["corpus_note"])
        add("")
    add("## Corpus")
    add("")
    add("- bodies parsed: **%d**" % result["total_bodies"])
    if result.get("expected_bodies"):
        add("- expected vendor corpus: **%d**" % result["expected_bodies"])
    add("- forms: %s" % (", ".join("%s=%d" % (k, v) for k, v in sorted(result["forms"].items())) or "none"))
    add("- envelope fit: **%s** (%d/%d)" % (
        "n/a" if result["envelope_pct"] is None else "%.1f%%" % result["envelope_pct"],
        result["envelope_fit"], result["total_bodies"]))
    add("- assignment fit: **%s** (%d/%d)" % (
        "n/a" if result["assignment_pct"] is None else "%.1f%%" % result["assignment_pct"],
        result["assignment_fit"], result["total_bodies"]))
    add("- operand-enum fit (sop form, known/unambiguous codes only): **%s** (%d/%d)" % (
        "n/a" if result["operand_enum_pct"] is None else "%.1f%%" % result["operand_enum_pct"],
        result["operand_enum_fit"], result["total_bodies"]))
    add("- K1: **%s**" % result["k1"])
    if result.get("census"):
        c = result["census"]
        add("- census: %s (total %d); maximum assignment fit **%.1f%%** (%d non-assignable)"
            % (json.dumps(c["counts"], sort_keys=True), c["total"],
               c["max_assignment_pct"], c["non_assignable"]))
        add("- K1 upper bound from the census: **%s**" % c["k1_upper_bound"])
    add("")
    add("## Field-assignment matrix")
    add("")
    add("| location | bits | field | status | evidence |")
    add("|---|---|---|---|---|")
    for row in FIELD_MATRIX:
        add("| %s | `%s` | %s | **%s** | %s |" % row)
    add("")
    add("## Observed domains in this corpus")
    add("")
    for key in ("jop", "clamp", "neg", "oneminus", "abs", "code_usage", "unseen_codes",
                "B4", "B9", "B2_mid", "B2_high", "B3_high", "B7_high"):
        add("- `%s`: %s" % (key, json.dumps(result.get(key), sort_keys=True)))
    add("- alias-code bodies (code 2, 7 or 9): **%d / %d**" % (
        result["alias_bodies"], result["total_bodies"]))
    add("- observed constants: %s" % json.dumps(result.get("observed_constants"), sort_keys=True))
    add("- global blockers: %s" % (", ".join(result.get("global_blockers") or []) or "none"))
    add("- mad tail pairs (B10,B11): %s" % json.dumps(result.get("mad_tail"), sort_keys=True))
    add("")
    add("## Operand code position matrix")
    add("")
    add("| position | observed codes (count) |")
    add("|---|---|")
    for p in SOP_OPERANDS:
        c = result["code_by_position"].get(p) or {}
        add("| %s | %s |" % (p, ", ".join("%d:%d" % (k, v) for k, v in sorted(c.items())) or "-"))
    add("")
    if result.get("enum_conflicts") is not None:
        add("## Operand enum check against supplied source slots")
        add("")
        add("- bodies with slot labels: %d" % result["slot_bodies"])
        if result["enum_conflicts"]:
            add("- conflicts: %s" % json.dumps(result["enum_conflicts"], sort_keys=True))
        else:
            add("- no conflicts: one code -> one slot per position in this corpus")
        add("")
    add("## Per-body rows")
    add("")
    add("| tag | form | group | len | jop | clamp | neg | oneminus | abs | a b c d e f g h | B4 | B9 | envelope | operand enum | assignment | unexplained bytes | blockers |")
    add("|---|---|---|---:|---:|---:|---:|---:|---|---|---|---|---|---|---|---|---|")
    for row in result["rows"][:max_rows]:
        codes = row["codes"] or {}
        code_s = " ".join(str(codes.get(p, "-")) for p in SOP_OPERANDS)
        add("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            row["tag"], row["form"], row["group"] or "-", row["body_len"], row["jop"], row["clamp"], row["neg"],
            row["oneminus"], "-" if row["abs"] is None else "0x%02x" % row["abs"], code_s,
            "-" if row["B4"] is None else "0x%02x" % row["B4"],
            "-" if row["B9"] is None else "0x%02x" % row["B9"],
            "yes" if row["fit_envelope"] else "no",
            "yes" if row["fit_operand_enum"] else "no",
            "yes" if row["fit_assignment"] else "no",
            ", ".join(row["unexplained"]) or "-",
            ", ".join(row["blockers"]) or "-"))
    if len(result["rows"]) > max_rows:
        add("")
        add("(%d more rows in the JSON output)" % (len(result["rows"]) - max_rows))
    add("")
    add("## Blocker counts")
    add("")
    for k, v in sorted(result["blocker_counts"].items()):
        add("- `%s`: %d" % (k, v))
    if not result["blocker_counts"]:
        add("- none")
    add("")
    add("## Ranked unknowns")
    add("")
    add("1. **4-bit operand enum** — code 2 aliases S0-plain and S1, code 7 aliases S4/S5, code 9 "
        "aliases S0.E1 and a constant.  %d of %d parsed bodies contain one of these codes." % (
            result["alias_bodies"], result["total_bodies"]))
    add("2. **mad/U8 form** — 13-byte body; only head `B0,B1`, other `B5,B6` and tail `B10,B11` "
        "nibbles are observed (lane round 2); no field assignment.")
    add("3. **`body[9]`** — output-select / rfmt candidate; %d distinct value(s) here." % len(result["B9"]))
    add("4. **`body[4]`** — %d distinct value(s) here; observed range 0xc0..0xdf." % len(result["B4"]))
    add("5. **`B2[3:2]`, `B2[7:5]`, `B3[7:3]`, `B7[7:2]`** — not assigned; over this corpus: "
        + ", ".join("%s=%s" % (k, "constant" if result["observed_constants"].get(k) else "varies")
                    for k in ("B2[3:2]", "B2[7:5]", "B3[7:3]", "B7[7:2]")) + ".")
    add("6. **7-byte f16 form selector** — one sample, not decoded.")
    return "\n".join(L).rstrip() + "\n"


# ---------------------------------------------------------------------------------------------
# Self-test / fixtures
# ---------------------------------------------------------------------------------------------

def _sop_fixture():
    # Synthetic body built from the documented solved fields only; not vendor data.
    body = bytearray(10)
    body[0] = (3 << 4) | 2          # b=3, a=2
    body[1] = (4 << 4) | 3          # d=4, c=3
    body[2] = (1 << 4) | 0b0101     # clamp=1, oneminus=0b0101
    body[3] = 2                     # jop=2 (min), selector bit 2 = 0
    body[4] = 0xC0                  # observed constant shape
    body[5] = (3 << 4) | 2          # f=3, e=2
    body[6] = (4 << 4) | 3          # h=4, g=3
    body[7] = 0x05                  # neg
    body[8] = 0x10                  # abs on a
    body[9] = 0x20                  # unresolved output select, constant fixture
    return bytes(body)


def _mad_fixture():
    body = bytes([0x12, 0x34, 0x56, 0x04, 0xC0, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0])
    return body


def _group_fixture(body, end=True):
    # ext header, 3 header bytes, 12 words = 24 bytes total
    words = 12
    b0 = (3 << 4) | words
    b1 = 0x80 | (0 << 4) | (1 << 3) | (0 << 2) | (1 << 1) | 0   # ext, oporg 0, olchk, w0p
    b2 = (0x80 if end else 0) | (0 << 5) | (0 << 4) | (0 << 3) | (0 << 1) | 0
    head = bytes([b0, b1, b2])
    raw = head + bytes([OPCODE]) + body
    if len(raw) < words * 2:
        raw += bytes([0xFF] * (words * 2 - len(raw)))
    return raw[:words * 2]


def selftest():
    sop = _sop_fixture()
    d = decode_body(sop, "sop")
    assert d["fit_envelope"], d["envelope_reasons"]
    assert d["solved"]["a"] == 2 and d["solved"]["b"] == 3
    assert d["solved"]["c"] == 3 and d["solved"]["d"] == 4
    assert d["solved"]["e"] == 2 and d["solved"]["f"] == 3
    assert d["solved"]["g"] == 3 and d["solved"]["h"] == 4
    assert d["solved"]["jop"] == 2 and d["solved"]["clamp"] == 1
    assert d["solved"]["oneminus"] == 0b0001 and d["observed"]["B2[3:2]"] == 1
    assert d["solved"]["neg"] == 1 and (d["observed"]["B7[7:2]"] & 1) == 1
    assert d["solved"]["abs"] == 0x10

    mad = decode_body(_mad_fixture(), "mad")
    assert mad["fit_envelope"], mad["envelope_reasons"]
    assert "form-mad-unassigned" in mad["assignment_blockers"]

    f16 = decode_body(F16_SAMPLE[1:], "f16")
    assert f16["fit_envelope"], f16["envelope_reasons"]
    assert f16["body_len"] == 6

    grp = _group_fixture(sop)
    assert len(grp) == 24
    chain = scan_chain(grp, 0)
    assert chain and len(chain) == 1 and chain[0][1]["end"]
    rec = decode_bytes("fixture", grp)
    assert rec["input"] == "group" and rec["form"] == "sop"
    assert rec["fit_envelope"], rec["envelope_reasons"]

    # Length/form disagreement must not pass.
    bad = decode_body(sop[:9], "sop")
    assert not bad["fit_envelope"]

    res = evaluate([decode_bytes("sop", sop), decode_bytes("mad", _mad_fixture()),
                    decode_bytes("f16", F16_SAMPLE)])
    assert res["total_bodies"] == 3
    assert res["envelope_fit"] == 3
    print("selftest ok: sop/mad/f16 body decode, full group scan, %d fixtures, envelope %d/%d" %
          (res["total_bodies"], res["envelope_fit"], res["total_bodies"]))


# ---------------------------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description="Decode/evaluate vendor F16SOP bodies (host only).")
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--selftest", action="store_true", help="run the built-in fixtures")
    src.add_argument("--bodies", nargs="+", help="text/JSONL corpus file(s)")
    src.add_argument("--dump", nargs="+", help="raw dump file(s), FILE[@OFFSET]")
    src.add_argument("--corpus", nargs="+", help="directory or file corpus")
    ap.add_argument("--auto-scan", action="store_true", help="search raw dumps for F16SOP chains")
    ap.add_argument("--json", action="store_true", help="emit JSON instead of Markdown")
    ap.add_argument("--markdown", action="store_true", help="emit Markdown (default)")
    ap.add_argument("--max-rows", type=int, default=200)
    ap.add_argument("--expected", type=int, default=0, help="expected corpus size (e.g. 537)")
    ap.add_argument("--census", default="",
                    help="form census as sop=482,mad=54,f16=1; computes the K1 upper bound")
    ap.add_argument("--note", default="", help="corpus provenance note for the report")
    args = ap.parse_args(argv)

    if args.selftest:
        selftest()
        return 0

    recs = []
    notes = []
    if args.bodies:
        for p in args.bodies:
            if p.lower().endswith((".jsonl", ".json")):
                recs.extend(read_jsonl_corpus(p))
            else:
                recs.extend(read_text_corpus(p))
    elif args.dump:
        for spec in args.dump:
            path, _, off = spec.partition("@")
            offset = int(off, 0) if off else 0
            rs, n = scan_dump(path, offset=offset, auto=args.auto_scan)
            notes.append("%s: %d chain(s), %d F16SOP group(s)" % (path, n, len(rs)))
            recs.extend(rs)
    elif args.corpus:
        recs, notes = collect_corpus(args.corpus, auto=args.auto_scan)
    elif args.census:
        recs = []
    else:
        ap.print_help()
        return 2

    note = args.note
    if notes:
        note = (note + " | " if note else "") + "; ".join(notes)
    census = None
    if args.census:
        census = {}
        for part in args.census.split(","):
            k, _, v = part.partition("=")
            if k.strip() and v.strip():
                census[k.strip()] = int(v.strip())
    result = evaluate(recs, expected=args.expected, corpus_note=note, census=census)

    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        sys.stdout.write(render_markdown(result, max_rows=args.max_rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
