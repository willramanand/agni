#!/usr/bin/env python3
"""A7 Unicode, IME & Sensitive-Field Redaction verification suite."""
from __future__ import annotations

import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CORPUS_PATH = ROOT / "tests" / "android" / "a7_unicode_corpus.json"


def utf16_len(s: str) -> int:
    return len(s.encode("utf-16-le")) // 2


def prev_grapheme_index_u16(s: str, u16_pos: int) -> int:
    raw = s.encode("utf-16-le")
    prefix = raw[: u16_pos * 2].decode("utf-16-le")
    if not prefix:
        return 0
    cps = list(prefix)
    idx = len(cps) - 1

    def is_join_or_mark(ch: str) -> bool:
        cp = ord(ch)
        return (
            cp == 0x200D
            or 0x0300 <= cp <= 0x036F
            or 0x0591 <= cp <= 0x05C7
            or 0x064B <= cp <= 0x065F
            or 0x0900 <= cp <= 0x094F
            or 0xFE00 <= cp <= 0xFE0F
            or 0x1F3FB <= cp <= 0x1F3FF
        )

    while idx > 0 and (is_join_or_mark(cps[idx]) or ord(cps[idx - 1]) == 0x200D):
        idx -= 1
    return utf16_len("".join(cps[:idx]))


def test_unicode_corpus() -> None:
    corpus = json.loads(CORPUS_PATH.read_text(encoding="utf-8"))
    assert corpus["schema"] == 1
    ids = set()
    for case in corpus["cases"]:
        cid = case["id"]
        ids.add(cid)
        if "text" in case:
            t = case["text"]
            u16 = utf16_len(t)
            if "expect_utf16_units" in case:
                assert u16 == case["expect_utf16_units"], f"{cid}: {u16} != {case['expect_utf16_units']}"
            if "expect_codepoints" in case:
                assert len(t) == case["expect_codepoints"], f"{cid}: {len(t)} != {case['expect_codepoints']}"
            # Round-trip UTF-8 <-> UTF-16 exactness
            rt = t.encode("utf-8").decode("utf-8").encode("utf-16-le").decode("utf-16-le")
            assert rt == t, f"{cid}: round-trip mismatch"
        if cid == "emoji_zwj_family":
            t = case["text"]
            # Delete B then entire ZWJ astronaut cluster in ONE grapheme step.
            assert t[:-1] == "A👩‍🚀"
            end_zwj = utf16_len("A👩‍🚀")
            cut = prev_grapheme_index_u16("A👩‍🚀", end_zwj)
            assert cut == 1, f"expected cut at 1 after A, got {cut}"
        if cid == "surrogate_pair_delete":
            t = case["text"]
            # Deleting rocket must remove both UTF-16 surrogate units.
            cut = prev_grapheme_index_u16("X🚀", utf16_len("X🚀"))
            assert cut == 1, f"expected surrogate pair deleted as single cluster, got {cut}"
        if "composing_steps" in case:
            commit = case["commit"]
            assert utf16_len(commit) == case["expect_utf16_units"]
            assert len(commit) == case["expect_codepoints"]
    required = {
        "bidi_arabic",
        "bidi_hebrew",
        "latin_combining_marks",
        "devanagari_conjunct",
        "cjk_composition",
        "emoji_zwj_family",
        "surrogate_pair_delete",
        "embedded_nul",
    }
    assert required.issubset(ids), f"missing corpus entries: {required - ids}"


def test_ime_redaction_and_stale_guard_present() -> None:
    ime_agni = (ROOT.parent / "agni-packages" / "packages" / "veyl" / "src" / "android" / "ime.agni").read_text(
        encoding="utf-8"
    )
    ime_kt = (
        ROOT.parent
        / "agni-packages"
        / "packages"
        / "veyl"
        / "android-host"
        / "src"
        / "main"
        / "kotlin"
        / "dev"
        / "agni"
        / "veyl"
        / "android"
        / "VeylInputConnection.kt"
    ).read_text(encoding="utf-8")
    for src in (ime_agni, ime_kt):
        assert "stale_revision" in src or "STALE_REVISION" in src
        assert "resync_required" in src or "resyncRequired" in src
        assert "REDACTED" in src


def main() -> int:
    test_unicode_corpus()
    test_ime_redaction_and_stale_guard_present()
    print("A7_UNICODE_IME_TESTS: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
