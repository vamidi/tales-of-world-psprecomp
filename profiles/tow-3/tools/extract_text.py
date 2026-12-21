#!/usr/bin/env python3
"""Extract Japanese text from the Tales of the World: Radiant Mythology 3 data.

The game ships its resources inside ``namco.bdi``, a 992 MB container of
concatenated EZBIND archives.  Many EZBIND entries are themselves raw or
gzip-compressed EZBIND archives, so the extractor walks the archive tree
recursively and runs a format-specific text extractor on text-bearing
resources:

* ``.scr``  - FaceChat event scripts; NUL-terminated EUC-JP strings embedded in
  binary bytecode (CRLF is the in-game line break).
* ``.txz``  - quest message tables; Shift-JIS strings indexed by an
  ``(id, offset)`` table.  Line breaks are the literal two-character ``\\n``.
* ``.bin``  - ``CharGuideText*.bin`` profile tables; NUL-terminated EUC-JP
  strings indexed by an offset table, plus NUL-string fallback for other bins.
* ``.zqe`` - effect resources containing embedded EUC-JP/Shift-JIS kana runs.
* ``NPJH50353_EBOOT.BIN`` ``.rodata`` - NUL-terminated EUC-JP UI labels,
  character-creation text, item/skill descriptions and battle messages
  (``archive="EBOOT"``, file offsets suitable for reinsertion).  Single-kanji
  fragments are kept only when adjacent to a real string.

Outputs are written below ``out/tow3_text`` by default (game data stays out of
git):

* ``text_records.jsonl``  - one JSON object per extracted string with location,
  encoding, method and byte offsets suitable for a later reinsertion tool.
* ``translation_template.csv`` - UTF-8 CSV template with an empty ``english``
  column for translators.
* ``summary.json`` - coverage/statistics per extension and method.

Example::

    python profiles/tow-3/tools/extract_text.py --out out/tow3_text
    python profiles/tow-3/tools/extract_text.py --keyword ニューゲーム --keyword 名前
"""

from __future__ import annotations

import argparse
import bisect
import collections
import csv
import gzip
import json
import mmap
import re
import struct
import sys
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Iterator, Optional

EZBIND_MAGIC = b"EZBIND\x00\x00"
GZIP_MAGIC = b"\x1f\x8b"
MAX_ARCHIVE_ENTRIES = 300_000
MAX_NAME_BYTES = 260

# Extensions known (or plausibly able) to hold Japanese text.  Image, audio,
# model and animation payloads are skipped; .ppt menu images can contain baked
# text and must be handled separately.
TEXT_EXTENSIONS = {
    ".scr",
    ".txz",
    ".bin",
    ".zqe",
}

# Entry extensions that can hold a nested EZBIND archive (raw or gzip).
NESTED_ARCHIVE_EXTENSIONS = {".arc", ".bin"}

# Default keywords that locate title/menu, character-creation and common menu
# strings while surveying the corpus.
DEFAULT_KEYWORDS = [
    "ニューゲーム",
    "つづき",
    "コンティニュー",
    "キャラクター",
    "キャラメイク",
    "名前",
    "性別",
    "種族",
    "職業",
    "プロフィール",
    "マイソロ",
    "はじめ",
    "はじめる",
    "セーブ",
    "ロード",
    "タウン",
    "シティ",
    "作成",
    "登録",
    "決定",
    "もどる",
    "戻る",
    "ゲームを",
    "データ",
    "オプション",
    "メニュー",
    "タイトル",
    "ストーリー",
    "アドベンチャー",
    "スキル",
    "装備",
    "所持",
    "依頼",
    "クエスト",
    "ギルド",
    "キャンセル",
    "はい",
    "いいえ",
]

# CJK ranges used by the quality checks.
HIRAGANA = (0x3040, 0x309F)
KATAKANA = (0x30A0, 0x30FF)
KANJI = (0x4E00, 0x9FFF)
CJK_PUNCT = {
    0x3000,  # ideographic space
    0x3001,  # 、
    0x3002,  # 。
    0x300C,  # 「
    0x300D,  # 」
    0x300E,  # 『
    0x300F,  # 』
    0x3010,  # 【
    0x3011,  # 】
    0x301C,  # 〜
    0x30FB,  # ・
    0x30FC,  # ー
    0xFF01,  # ！
    0xFF08,  # （
    0xFF09,  # ）
    0xFF0B,  # ＋
    0xFF0D,  # －
    0xFF1F,  # ？
    0xFF5E,  # ～
    0x2026,  # …
    0x2015,  # ―
    0x2010,  # ‐
    0x2018,
    0x2019,
    0x201C,
    0x201D,
    0x25CB,  # ○
    0x25CE,  # ◎
    0x25CF,  # ●
    0x25A0,  # ■
    0x25A1,  # □
    0x25C6,  # ◆
    0x25C7,  # ◇
    0x2605,  # ★
    0x2606,  # ☆
    0x2190,
    0x2191,
    0x2192,
    0x2193,
}
CONTROL_ALLOWED = {"\t", "\n", "\r"}

# Byte-level runs of printable characters and double-byte characters.  Used to
# find text embedded in binary resources without a NUL terminator.
EUC_RUN_RE = re.compile(
    rb"(?:[\xA1-\xFE][\xA1-\xFE]|[\x09\x0A\x0D\x20-\x7E])+"
)
SJIS_RUN_RE = re.compile(
    rb"(?:[\x81-\x9F\xE0-\xFC][\x40-\x7E\x80-\xFC]|[\x09\x0A\x0D\x20-\x7E])+"
)


@dataclass(frozen=True)
class ArchiveEntry:
    name: str
    size: int
    data_offset: int


@dataclass(frozen=True)
class Archive:
    offset: int
    count: int
    version: int
    entries: tuple[ArchiveEntry, ...]


@dataclass(frozen=True)
class TextRecord:
    archive: str
    path: str
    extension: str
    method: str
    encoding: str
    offset: int
    byte_length: int
    text: str


def _is_kana(ch: str) -> bool:
    code = ord(ch)
    return HIRAGANA[0] <= code <= HIRAGANA[1] or KATAKANA[0] <= code <= KATAKANA[1]


def _is_japanese(ch: str) -> bool:
    code = ord(ch)
    return (
        HIRAGANA[0] <= code <= HIRAGANA[1]
        or KATAKANA[0] <= code <= KATAKANA[1]
        or KANJI[0] <= code <= KANJI[1]
    )


def _is_allowed_symbol(code: int) -> bool:
    """Symbols commonly used in Japanese game UI text."""
    if code in (0x00D7, 0x00F7, 0x00B0, 0x00B1, 0x00A9, 0x00AE):
        return True  # × ÷ ° ± © ®
    return (
        0x2000 <= code <= 0x27BF  # punctuation, arrows, math, shapes, ♪ etc.
        or 0x2460 <= code <= 0x24FF  # enclosed alphanumerics
        or 0x3000 <= code <= 0x303F  # CJK symbols and punctuation (々 etc.)
        or 0xFF00 <= code <= 0xFFEF  # fullwidth forms and halfwidth kana
    )


def _analyze_text(text: str) -> Optional[tuple[int, int, int, int]]:
    """Classify characters and reject anything unlikely in game text.

    Returns (hiragana, katakana, kanji, ascii_printable) counts, or None if the
    string contains control characters, private-use code points, or scripts
    that random binary bytes tend to produce.
    """
    hiragana = katakana = kanji = ascii_printable = 0
    for ch in text:
        if ch in CONTROL_ALLOWED:
            continue
        code = ord(ch)
        if code < 0x20 or code == 0x7F:
            return None
        if 0xE000 <= code <= 0xF8FF:  # private-use area -> binary noise
            return None
        if HIRAGANA[0] <= code <= HIRAGANA[1]:
            hiragana += 1
        elif KATAKANA[0] <= code <= KATAKANA[1]:
            katakana += 1
        elif KANJI[0] <= code <= KANJI[1]:
            kanji += 1
        elif 0x20 <= code < 0x7F:
            ascii_printable += 1
        elif code in CJK_PUNCT or _is_allowed_symbol(code):
            pass
        else:
            # Hangul, emoji, rare scripts from random bytes: reject.
            return None
    return hiragana, katakana, kanji, ascii_printable


def looks_like_japanese(
    text: str, *, allow_katakana_only: bool = True, strict_run: bool = False
) -> bool:
    """Return True when decoded text is plausible game text rather than noise.

    Binary bytes can accidentally decode into rare kanji under strict EUC-JP or
    Shift-JIS, so require kana and reject control/PUA characters.  Hiragana is
    the strongest signal; katakana-only labels (e.g. "セーブ") are accepted when
    the whole string is clean Japanese punctuation/katakana.  ``strict_run`` is
    used for unanchored kana-run scans of binary resources where random byte
    sequences are much more likely.
    """
    if not text:
        return False
    stats = _analyze_text(text)
    if stats is None:
        return False
    hiragana, katakana, kanji, ascii_printable = stats
    japanese = hiragana + katakana + kanji
    if strict_run:
        if hiragana >= 2:
            return True
        return katakana >= 2 and katakana >= kanji and ascii_printable <= 2
    if japanese == 0:
        return False
    if japanese < 2 and not (hiragana >= 1 and len(text) >= 2):
        return False
    if hiragana >= 1:
        return True
    if not allow_katakana_only:
        return False
    # Katakana/kanji-only labels: require at least two katakana and that the
    # non-ASCII content is predominantly katakana (not random kanji noise).
    return katakana >= 2 and katakana * 2 >= japanese and ascii_printable <= japanese * 2


def looks_like_eboot_japanese(text: str) -> bool:
    """Validate NUL-terminated EUC-JP strings from the EBOOT .rodata section.

    Unlike script payloads, the EBOOT string tables contain many short labels
    with no kana ("名前：", "決定", "髪型", "顔"), so a relaxed rule is needed.
    Single-kanji candidates are filtered later by neighboring string context.
    """
    if not text:
        return False
    stats = _analyze_text(text)
    if stats is None:
        return False
    hiragana, katakana, kanji, ascii_printable = stats
    japanese = hiragana + katakana + kanji
    if japanese == 0:
        return False
    if hiragana >= 2:
        return True
    if hiragana == 1:
        return japanese >= 2 and ascii_printable == 0
    if ascii_printable >= 2:
        return False
    if ascii_printable == 1 and japanese <= 2:
        return False
    if katakana >= 2 and katakana >= kanji:
        return True
    if kanji >= 2:
        return True
    if kanji == 1 and len(text) == 1 and ascii_printable == 0:
        return True
    return katakana >= 1 and japanese >= 1 and ascii_printable == 0 and len(text) <= 10


def elf32_section_range(data: bytes, section_name: str) -> Optional[tuple[int, int]]:
    """Return (file_offset, size) for an ELF32 section, or None."""
    if len(data) < 0x34 or data[:4] != b"\x7fELF" or data[4] != 1:
        return None
    shoff = struct.unpack_from("<I", data, 0x20)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    if shentsize < 40 or shnum == 0 or shstrndx >= shnum:
        return None
    if shoff + shnum * shentsize > len(data):
        return None
    str_header = shoff + shstrndx * shentsize
    str_offset, str_size = struct.unpack_from("<II", data, str_header + 0x10)
    if str_offset + str_size > len(data):
        return None
    names = data[str_offset : str_offset + str_size]
    for index in range(shnum):
        header = shoff + index * shentsize
        name_offset, _type, _flags, _addr, offset, size = struct.unpack_from(
            "<IIIIII", data, header
        )
        if name_offset >= len(names):
            continue
        end = names.find(b"\x00", name_offset)
        if end < 0:
            continue
        if names[name_offset:end].decode("latin1") == section_name:
            return offset, size
    return None


def normalize_text(text: str) -> str:
    return text.replace("\r\n", "\n").replace("\r", "\n")


def try_decode(data: bytes, encoding: str) -> Optional[str]:
    try:
        return data.decode(encoding)
    except (UnicodeDecodeError, LookupError):
        return None


class ArchiveParser:
    """Parse and validate EZBIND archives from a byte buffer."""

    def __init__(self, buffer, length: int):
        self._buffer = buffer
        self._length = length

    def parse_at(self, offset: int) -> Optional[Archive]:
        if offset < 0 or offset + 0x10 > self._length:
            return None
        if bytes(self._buffer[offset : offset + 8]) != EZBIND_MAGIC:
            return None
        count, version = struct.unpack_from("<II", self._buffer, offset + 8)
        if count == 0 or count > MAX_ARCHIVE_ENTRIES:
            return None
        table_end = offset + 0x10 + count * 16
        if table_end > self._length:
            return None
        entries = []
        for index in range(count):
            name_offset, size, data_offset, _hash = struct.unpack_from(
                "<IIII", self._buffer, offset + 0x10 + index * 16
            )
            abs_name = offset + name_offset
            abs_data = offset + data_offset
            if (
                size == 0
                or abs_name >= self._length
                or abs_data + size > self._length
            ):
                return None
            name_end = self._buffer.find(
                b"\x00", abs_name, min(abs_name + MAX_NAME_BYTES, self._length)
            )
            if name_end < 0 or name_end == abs_name:
                return None
            raw_name = bytes(self._buffer[abs_name:name_end])
            if any(byte < 32 or byte >= 127 for byte in raw_name):
                return None
            entries.append(
                ArchiveEntry(raw_name.decode("ascii"), size, data_offset)
            )
        return Archive(
            offset=offset,
            count=count,
            version=version,
            entries=tuple(entries),
        )

    def parse_bytes(self, data: bytes) -> Optional[Archive]:
        return ArchiveParser(data, len(data)).parse_at(0)

    def find_all(self) -> list[Archive]:
        archives = []
        cursor = 0
        while True:
            index = self._buffer.find(EZBIND_MAGIC, cursor)
            if index < 0:
                break
            cursor = index + len(EZBIND_MAGIC)
            archive = self.parse_at(index)
            if archive is not None:
                archives.append(archive)
        return archives


class BdiCorpus:
    """The namco.bdi container: concatenated EZBIND archives with nesting."""

    def __init__(self, path: Path):
        self.path = path
        self._file = path.open("rb")
        self._mmap = mmap.mmap(self._file.fileno(), 0, access=mmap.ACCESS_READ)
        self._parser = ArchiveParser(self._mmap, len(self._mmap))
        self._all_archives = self._parser.find_all()
        self._root_archives = self._find_roots()

    @property
    def archive_count(self) -> int:
        return len(self._all_archives)

    @property
    def root_archives(self) -> list[Archive]:
        return self._root_archives

    def close(self) -> None:
        if self._mmap is not None:
            self._mmap.close()
            self._mmap = None
            self._file.close()

    def _find_roots(self) -> list[Archive]:
        """Return archives that are not payload entries of another archive."""
        intervals: list[tuple[int, int]] = []
        for archive in self._all_archives:
            for entry in archive.entries:
                start = archive.offset + entry.data_offset
                intervals.append((start, start + entry.size))
        intervals.sort()
        merged: list[list[int]] = []
        for start, end in intervals:
            if merged and start <= merged[-1][1]:
                if end > merged[-1][1]:
                    merged[-1][1] = end
            else:
                merged.append([start, end])
        starts = [interval[0] for interval in merged]

        roots = []
        for archive in self._all_archives:
            position = bisect.bisect_right(starts, archive.offset) - 1
            if position >= 0 and merged[position][0] <= archive.offset < merged[position][1]:
                continue
            roots.append(archive)
        return roots

    def _read_range(self, start: int, size: int) -> bytes:
        return bytes(self._mmap[start : start + size])

    def iter_payloads(self) -> Iterator["PayloadFile"]:
        """Yield text-bearing payloads from the archive tree.

        Nested EZBIND archives occur in ``.arc``/``.bin`` entries (raw or gzip
        wrapped) and are walked recursively.  Entries that cannot hold text are
        skipped without reading or decompressing their payload.
        """
        def walk(
            archive_label: str,
            prefix: str,
            entries: tuple[ArchiveEntry, ...],
            read_entry,
        ) -> Iterator["PayloadFile"]:
            children: list[tuple[str, Archive, bytes]] = []
            for entry in entries:
                extension = Path(entry.name).suffix.lower()
                path = f"{prefix}/{entry.name}"
                if extension in NESTED_ARCHIVE_EXTENSIONS:
                    payload = gunzip(read_entry(entry))
                    nested = self._parser.parse_bytes(payload)
                    if nested is not None:
                        children.append((path, nested, payload))
                        continue
                    if extension in TEXT_EXTENSIONS:
                        yield PayloadFile(archive_label, path, extension, payload)
                    continue
                if extension not in TEXT_EXTENSIONS:
                    continue
                yield PayloadFile(
                    archive_label, path, extension, gunzip(read_entry(entry))
                )
            for child_path, nested, payload in children:
                yield from walk(
                    archive_label,
                    child_path,
                    nested.entries,
                    lambda entry, data=payload: data[
                        entry.data_offset : entry.data_offset + entry.size
                    ],
                )

        for archive in self._root_archives:
            archive_label = f"0x{archive.offset:08x}"
            base = archive.offset
            yield from walk(
                archive_label,
                f"archive@{archive.offset:08x}",
                archive.entries,
                lambda entry, root=base: self._read_range(
                    root + entry.data_offset, entry.size
                ),
            )


def gunzip(payload: bytes) -> bytes:
    if payload[:2] == GZIP_MAGIC:
        try:
            return gzip.decompress(payload)
        except (OSError, EOFError):
            return payload
    return payload


@dataclass(frozen=True)
class PayloadFile:
    archive: str
    path: str
    extension: str
    data: bytes


class TextExtractors:
    """Format-specific text extraction helpers."""

    @staticmethod
    def extract_nul_strings(raw: bytes, encoding: str) -> list[tuple[int, int, str]]:
        results = []
        position = 0
        for part in raw.split(b"\x00"):
            if len(part) >= 4:
                text = try_decode(part, encoding)
                if text is not None:
                    text = normalize_text(text)
                    if looks_like_japanese(text):
                        results.append((position, len(part), text))
            position += len(part) + 1
        return results

    @classmethod
    def extract_kana_runs(
        cls, raw: bytes, encoding: str
    ) -> list[tuple[int, int, str]]:
        pattern = EUC_RUN_RE if encoding == "euc_jp" else SJIS_RUN_RE
        results = []
        for match in pattern.finditer(raw):
            chunk = match.group()
            if len(chunk) < 4:
                continue
            text = try_decode(chunk, encoding)
            if text is None:
                continue
            text = normalize_text(text)
            if looks_like_japanese(text, strict_run=True):
                results.append((match.start(), len(chunk), text))
        return results

    @staticmethod
    def extract_txz(raw: bytes) -> list[tuple[int, int, str]]:
        if len(raw) < 4:
            return []
        count = struct.unpack_from("<I", raw, 0)[0]
        table_end = 4 + count * 8
        if count == 0 or count > 100_000 or table_end > len(raw):
            return []
        pairs = []
        previous_offset = 0
        for index in range(count):
            entry_id, offset = struct.unpack_from("<II", raw, 4 + index * 8)
            if index == 0 and offset < table_end:
                return []
            if index > 0 and offset < previous_offset:
                return []
            previous_offset = offset
            pairs.append((entry_id, offset))
        results = []
        for index, (_entry_id, offset) in enumerate(pairs):
            end = pairs[index + 1][1] if index + 1 < len(pairs) else len(raw)
            if offset >= len(raw) or end > len(raw) or end <= offset:
                continue
            chunk = raw[offset:end]
            text = try_decode(chunk, "cp932")
            if text is None:
                continue
            text = normalize_text(text.rstrip("\x00"))
            if text and any(_is_japanese(ch) for ch in text):
                results.append((offset, len(chunk), text))
        return results

    @staticmethod
    def extract_offset_table(raw: bytes, encoding: str) -> list[tuple[int, int, str]]:
        """Extract NUL-terminated strings indexed by a u32 offset table."""
        if len(raw) < 8:
            return []
        count = struct.unpack_from("<I", raw, 0)[0]
        table_end = 4 + count * 4
        if count == 0 or count > 100_000 or table_end > len(raw):
            return []
        offsets = [struct.unpack_from("<I", raw, 4 + index * 4)[0] for index in range(count)]
        if offsets[0] != 0 or offsets != sorted(offsets):
            return []
        data = raw[table_end:]
        if offsets[-1] >= len(data):
            return []
        decoded_ok = 0
        results = []
        for index, offset in enumerate(offsets):
            end = offsets[index + 1] if index + 1 < count else len(data)
            chunk = data[offset:end].rstrip(b"\x00")
            if not chunk:
                continue
            text = try_decode(chunk, encoding)
            if text is None:
                continue
            text = normalize_text(text)
            if looks_like_japanese(text):
                decoded_ok += 1
                results.append((table_end + offset, end - offset, text))
        if decoded_ok * 2 < count:
            return []
        return results

    @classmethod
    def extract_bin(cls, raw: bytes) -> tuple[str, str, list[tuple[int, int, str]]]:
        for encoding in ("euc_jp", "cp932"):
            table = cls.extract_offset_table(raw, encoding)
            if table:
                return "offset_table", encoding, table
        for encoding in ("euc_jp", "cp932"):
            strings = cls.extract_nul_strings(raw, encoding)
            if strings:
                return "nul_strings", encoding, strings
        return "nul_strings", "euc_jp", []


class TextExtractor:
    """Walk a BdiCorpus and extract all text records."""

    def __init__(self, corpus: BdiCorpus):
        self._corpus = corpus
        self._extractors = TextExtractors()

    def extract(self) -> list[TextRecord]:
        records: list[TextRecord] = []
        for payload_file in self._corpus.iter_payloads():
            raw = payload_file.data
            if not raw:
                continue
            extension = payload_file.extension
            if extension == ".scr":
                method, encoding = "nul_strings", "euc_jp"
                strings = self._extractors.extract_nul_strings(raw, encoding)
            elif extension == ".txz":
                method, encoding = "txz_table", "cp932"
                strings = self._extractors.extract_txz(raw)
            elif extension == ".bin":
                method, encoding, strings = self._extractors.extract_bin(raw)
            else:
                method, encoding, strings = "kana_runs", "euc_jp", []
                for candidate in ("euc_jp", "cp932"):
                    strings = self._extractors.extract_kana_runs(raw, candidate)
                    if strings:
                        encoding = candidate
                        break
            for offset, byte_length, text in strings:
                records.append(
                    TextRecord(
                        archive=payload_file.archive,
                        path=payload_file.path,
                        extension=extension,
                        method=method,
                        encoding=encoding,
                        offset=offset,
                        byte_length=byte_length,
                        text=text,
                    )
                )
        return records


class EbootTextExtractor:
    """Extract EUC-JP strings from the EBOOT's .rodata string tables."""

    SINGLE_KANJI_CONTEXT_BYTES = 0x60

    def __init__(self, path: Path):
        self.path = path

    def extract(self) -> list[TextRecord]:
        data = self.path.read_bytes()
        rodata = elf32_section_range(data, ".rodata")
        if rodata is None:
            return []
        section_offset, section_size = rodata
        section_end = min(section_offset + section_size, len(data))
        if section_offset >= section_end:
            return []

        candidates: list[tuple[int, int, str, bool]] = []
        position = section_offset
        for part in data[section_offset:section_end].split(b"\x00"):
            if len(part) >= 2:
                text = try_decode(part, "euc_jp")
                if text is not None:
                    text = normalize_text(text)
                    if looks_like_eboot_japanese(text):
                        single = (
                            len(text) == 1
                            and KANJI[0] <= ord(text) <= KANJI[1]
                        )
                        candidates.append((position, len(part), text, single))
            position += len(part) + 1

        # A lone kanji chunk inside binary data can decode as a rare kanji.
        # Keep single-kanji labels only when they sit beside a real string.
        strong_offsets = [
            offset for offset, _length, _text, single in candidates if not single
        ]
        records: list[TextRecord] = []
        for offset, byte_length, text, single in candidates:
            if single:
                insertion = bisect.bisect_left(strong_offsets, offset)
                nearby = bool(
                    insertion < len(strong_offsets)
                    and strong_offsets[insertion] - offset
                    <= self.SINGLE_KANJI_CONTEXT_BYTES
                ) or bool(
                    insertion > 0
                    and offset - strong_offsets[insertion - 1]
                    <= self.SINGLE_KANJI_CONTEXT_BYTES
                )
                if not nearby:
                    continue
            records.append(
                TextRecord(
                    archive="EBOOT",
                    path=self.path.name,
                    extension=".eboot",
                    method="euc_strings",
                    encoding="euc_jp",
                    offset=offset,
                    byte_length=byte_length,
                    text=text,
                )
            )
        return records


def summarize_records(records: list[TextRecord]) -> dict:
    stats: dict[str, dict[str, int]] = collections.defaultdict(
        lambda: {"records": 0, "characters": 0, "files": 0}
    )
    seen_files: set[tuple[str, str]] = set()
    for record in records:
        entry = stats[record.extension]
        entry["records"] += 1
        entry["characters"] += len(record.text)
        key = (record.archive, record.path)
        if key not in seen_files:
            seen_files.add(key)
            entry["files"] += 1
    return {
        "records": len(records),
        "characters": sum(len(record.text) for record in records),
        "by_extension": dict(sorted(stats.items())),
    }


def write_outputs(records: list[TextRecord], out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    records_path = out_dir / "text_records.jsonl"
    with records_path.open("w", encoding="utf-8", newline="\n") as handle:
        for index, record in enumerate(records, start=1):
            payload = asdict(record)
            payload["id"] = index
            handle.write(json.dumps(payload, ensure_ascii=False) + "\n")

    csv_path = out_dir / "translation_template.csv"
    with csv_path.open("w", encoding="utf-8-sig", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(
            [
                "id",
                "archive",
                "path",
                "extension",
                "method",
                "encoding",
                "offset",
                "byte_length",
                "japanese",
                "english",
            ]
        )
        for index, record in enumerate(records, start=1):
            writer.writerow(
                [
                    index,
                    record.archive,
                    record.path,
                    record.extension,
                    record.method,
                    record.encoding,
                    record.offset,
                    record.byte_length,
                    record.text,
                    "",
                ]
            )

    summary = summarize_records(records)
    with (out_dir / "summary.json").open("w", encoding="utf-8", newline="\n") as handle:
        json.dump(summary, handle, ensure_ascii=False, indent=2)
        handle.write("\n")


def default_bdi_path() -> Path:
    repo_root = Path(__file__).resolve().parents[3]
    return repo_root / "profiles" / "tow-3" / "game" / "root" / "PSP_GAME" / "USRDIR" / "namco.bdi"


def default_eboot_path() -> Path:
    repo_root = Path(__file__).resolve().parents[3]
    return repo_root / "profiles" / "tow-3" / "game" / "NPJH50353_EBOOT.BIN"


def default_out_dir() -> Path:
    repo_root = Path(__file__).resolve().parents[3]
    return repo_root / "out" / "tow3_text"


def parse_args(argv: Optional[list[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bdi", type=Path, default=default_bdi_path(), help="path to namco.bdi")
    parser.add_argument(
        "--eboot", type=Path, default=default_eboot_path(), help="path to NPJH50353_EBOOT.BIN"
    )
    parser.add_argument("--no-eboot", action="store_true", help="skip EBOOT .rodata strings")
    parser.add_argument("--out", type=Path, default=default_out_dir(), help="output directory")
    parser.add_argument(
        "--keyword",
        action="append",
        dest="keywords",
        help="keyword to search in extracted text (repeatable)",
    )
    parser.add_argument(
        "--keyword-hits",
        type=int,
        default=5,
        help="maximum hits printed per keyword (default: 5)",
    )
    parser.add_argument("--no-default-keywords", action="store_true", help="do not run built-in menu keyword survey")
    parser.add_argument("--quiet", action="store_true", help="suppress progress output")
    return parser.parse_args(argv)


def main(argv: Optional[list[str]] = None) -> int:
    args = parse_args(argv)
    if not args.bdi.is_file():
        print(f"error: namco.bdi not found: {args.bdi}", file=sys.stderr)
        return 2

    if not args.quiet:
        print(f"Scanning {args.bdi} ...", file=sys.stderr)
    corpus = BdiCorpus(args.bdi)
    try:
        if not args.quiet:
            print(
                f"Found {corpus.archive_count} EZBIND archives "
                f"({len(corpus.root_archives)} roots); extracting text ...",
                file=sys.stderr,
            )
        records = TextExtractor(corpus).extract()
    finally:
        corpus.close()

    if not args.no_eboot and args.eboot.is_file():
        if not args.quiet:
            print(f"Extracting EBOOT .rodata strings from {args.eboot} ...", file=sys.stderr)
        records.extend(EbootTextExtractor(args.eboot).extract())

    write_outputs(records, args.out)
    if not args.quiet:
        print(f"Wrote {args.out / 'text_records.jsonl'}", file=sys.stderr)
        print(f"Wrote {args.out / 'translation_template.csv'}", file=sys.stderr)
        print(f"Wrote {args.out / 'summary.json'}", file=sys.stderr)
        summary = summarize_records(records)
        print(f"Extracted {summary['records']} strings, {summary['characters']} characters")
        for extension, entry in summary["by_extension"].items():
            print(
                f"  {extension:6s} files={entry['files']} "
                f"strings={entry['records']} chars={entry['characters']}"
            )

    keywords = list(args.keywords or [])
    if not args.no_default_keywords:
        keywords = DEFAULT_KEYWORDS + keywords
    if keywords:
        print("Keyword survey:")
        for keyword in keywords:
            hits = []
            for record in records:
                if keyword in record.text:
                    hits.append(record)
                    if len(hits) >= args.keyword_hits:
                        break
            print(f"  {keyword}: {len(hits)}+ hit(s)")
            for hit in hits:
                snippet = hit.text.replace("\n", " / ")
                if len(snippet) > 90:
                    snippet = snippet[:90] + "..."
                print(f"    {hit.archive} {hit.path}: {snippet}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
