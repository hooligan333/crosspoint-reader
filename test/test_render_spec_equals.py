"""Every ReaderRenderSpec field must be compared in EpubReaderActivity::renderSpecEquals().

The next-section prebuild is adopted at a chapter boundary only when
renderSpecEquals(prebuiltSpec, lastRenderSpec) holds, and the adoption bypasses
Section::loadSectionFile()'s header check. The comparison is a hand-written
field list, so a field added to the struct (upstream's publisherFonts merged
cleanly and was missed this way) would let a chapter laid out under the old
value be shown. EpubReaderActivity.cpp has no host target, so this reads the
source.

Run: python3 test/test_render_spec_equals.py
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def spec_fields(header):
    match = re.search(r"struct ReaderRenderSpec \{(.*?)\n\};", header, re.S)
    assert match, "struct ReaderRenderSpec not found"
    fields = []
    for statement in strip_comments(match.group(1)).split(";"):
        statement = " ".join(statement.split())
        if not statement:
            continue
        # One plain data member per statement: `Type name` or `Type name = init`.
        declaration = re.fullmatch(r"[\w:]+ (\w+)(?: = [^,(){}]+)?", statement)
        assert declaration, f"unrecognized ReaderRenderSpec member: {statement!r}"
        fields.append(declaration.group(1))
    return fields


def comparator_body(source):
    match = re.search(
        r"bool EpubReaderActivity::renderSpecEquals\(const ReaderRenderSpec& a, const ReaderRenderSpec& b\) \{(.*?)\n\}",
        source,
        re.S,
    )
    assert match, "EpubReaderActivity::renderSpecEquals(a, b) not found"
    return strip_comments(match.group(1))


fields = spec_fields((ROOT / "lib/Epub/Epub/ReaderRenderSpec.h").read_text())
body = comparator_body((ROOT / "src/activities/reader/EpubReaderActivity.cpp").read_text())

assert fields, "no ReaderRenderSpec fields parsed"
missing = [name for name in fields if not re.search(rf"\ba\.{name}\s*==\s*b\.{name}\b", body)]
if missing:
    print(f"renderSpecEquals() does not compare: {', '.join(missing)}")
    sys.exit(1)
print(f"renderSpecEquals() compares all {len(fields)} ReaderRenderSpec fields")
