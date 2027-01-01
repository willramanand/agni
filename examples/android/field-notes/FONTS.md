# Field Notes Licensed Fallback Font Bundling Policy (A7-07)

Primary UI fonts (bundled from `packages/veyl/examples/assets/fonts/`):
- `Geist-Regular.ttf` / `Geist-Medium.ttf` / `Geist-SemiBold.ttf` / `Geist-Bold.ttf` (SIL Open Font License 1.1)
- `GeistMono-Regular.ttf` (SIL Open Font License 1.1)

Required script fallback chain for Unicode corpus coverage:
1. Latin / Cyrillic / Greek: `Geist-Regular.ttf` -> `NotoSans-Regular.ttf` (OFL-1.1)
2. Arabic (BiDi RTL + joining forms): `NotoNaskhArabic-Regular.ttf` (OFL-1.1)
3. Hebrew (BiDi RTL + niqqud combining marks): `NotoSansHebrew-Regular.ttf` (OFL-1.1)
4. Devanagari (conjuncts + matras): `NotoSansDevanagari-Regular.ttf` (OFL-1.1)
5. CJK (Han + Hangul + Kana composition): `NotoSansCJK-Regular.ttc` (OFL-1.1)
6. Emoji (ZWJ sequences + skin-tone modifiers + variation selectors): `NotoColorEmoji.ttf` (OFL-1.1)

Notes:
- Binary Noto font archives are NOT committed into git to keep repository size lean; the packaging step copies system/vendor OFL-1.1 fonts or downloads pinned SHA-256 artifacts into `app/src/main/assets/fonts/` and includes their license notices in `THIRD_PARTY_NOTICES.txt`.
- Field Notes bundles **zero** proprietary/unlicensed fonts.
