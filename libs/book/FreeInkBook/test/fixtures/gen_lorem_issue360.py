#!/usr/bin/env python3
"""Deterministic, licensed-EPUB-free reproduction of the issue #360 book shape.

The reporter's EPUB cannot ship in this repository. This generator makes a
synthetic book with the shape that mattered to the investigation:

  * 81 <itemref> entries (the attached rip has 81; the reporter's has 283),
  * a short third spine item (index 2) with ~1.8 KB of visible text, two
    display:none anchors, an in-document link, an <hr> rule and a small PNG,
  * stable bytes for a given invocation, including ZIP timestamps.

usage: gen_lorem_issue360.py <out.epub>
"""
import os
import random
import struct
import sys
import zipfile
import zlib

OUT = sys.argv[1]
SPINE_COUNT = 81
RNG = random.Random(360)

WORDS = (
    "lorem ipsum dolor sit amet consectetur adipiscing elit sed do eiusmod "
    "tempor incididunt ut labore et dolore magna aliqua enim ad minim veniam "
    "quis nostrud exercitation ullamco laboris nisi aliquip ex ea commodo "
    "consequat duis aute irure in reprehenderit voluptate velit esse cillum "
    "eu fugiat nulla pariatur excepteur sint occaecat cupidatat non proident "
    "sunt culpa qui officia deserunt mollit anim id est laborum"
).split()


def sentence():
    count = RNG.randint(8, 16)
    text = " ".join(RNG.choice(WORDS) for _ in range(count))
    return text[0].upper() + text[1:] + "."


def rich_spine_body():
    """Body text stays in the 1.7-2.0 KB range across deterministic runs."""
    parts = []
    visible_chars = 0
    paragraph = 0
    while visible_chars < 1800:
        sentences = [sentence() for _ in range(RNG.randint(2, 4))]
        text = " ".join(sentences)
        paragraph += 1
        parts.append(f'<p class="body" id="para{paragraph}">{text}</p>')
        visible_chars += len(text)
        if visible_chars >= 1800:
            break
    assert 1700 <= visible_chars <= 2000, visible_chars
    # Same structural records the report called out: hidden anchors, a link,
    # a rule and the embedded image. These do not count toward visible chars.
    structure = (
        '<p class="hidden" style="display:none;">'
        '<a id="hidden-anchor-a"/><a id="hidden-anchor-b"/></p>\n'
        '<p><a href="#para1">return to the first paragraph</a></p>\n'
        '<hr class="rule"/>\n'
        '<p><img src="../images/issue360.png" width="8" height="8" alt="synthetic"/></p>'
    )
    body = structure + "\n" + "\n".join(parts)
    return (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<html xmlns="http://www.w3.org/1999/xhtml"><head>'
        '<title>Issue 360 Short Spine</title>'
        '<link href="../styles.css" rel="stylesheet" type="text/css"/>'
        '</head><body>\n'
        '<div style="display:none;"><a id="GBS.0003.01"/></div>\n'
        f'{body}\n'
        '</body></html>\n'
    ), visible_chars


def png_chunk(tag, data):
    return (
        struct.pack(">I", len(data))
        + tag
        + data
        + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    )


def issue360_png():
    """8x8 grayscale PNG, hand-encoded so no image library is needed."""
    width = height = 8
    rows = b"".join(
        b"\x00" + bytes(0x00 if (x + y) % 2 else 0xFF for x in range(width))
        for y in range(height)
    )
    return (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0))
        + png_chunk(b"IDAT", zlib.compress(rows, 9))
        + png_chunk(b"IEND", b"")
    )


def xhtml(title, text):
    return (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<html xmlns="http://www.w3.org/1999/xhtml"><head>'
        f'<title>{title}</title></head><body>'
        f'<h1>{title}</h1><p>{text}</p></body></html>\n'
    )


rich, visible_chars = rich_spine_body()
manifest = [
    '<item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>',
    '<item id="css" href="styles.css" media-type="text/css"/>',
    '<item id="img-360" href="images/issue360.png" media-type="image/png"/>',
    '<item id="cover" href="text/cover.xhtml" media-type="application/xhtml+xml"/>',
    '<item id="intro" href="text/spine1.xhtml" media-type="application/xhtml+xml"/>',
    '<item id="rich" href="text/spine2.xhtml" media-type="application/xhtml+xml"/>',
]
spine = ['<itemref idref="cover"/>', '<itemref idref="intro"/>', '<itemref idref="rich"/>']
nav_items = [
    '<li><a href="text/cover.xhtml">Cover</a></li>',
    '<li><a href="text/spine1.xhtml">Introduction</a></li>',
    '<li><a href="text/spine2.xhtml">Issue 360 short spine</a></li>',
]
documents = [
    ("OEBPS/text/cover.xhtml", xhtml("Cover", "Synthetic issue 360 fixture.")),
    ("OEBPS/text/spine1.xhtml", xhtml("Introduction", "A deterministic lorem-ipsum book.")),
    ("OEBPS/text/spine2.xhtml", rich),
]
for i in range(3, SPINE_COUNT):
    ident = f"c{i:02d}"
    name = f"text/chapter{i:02d}.xhtml"
    manifest.append(f'<item id="{ident}" href="{name}" media-type="application/xhtml+xml"/>')
    spine.append(f'<itemref idref="{ident}"/>')
    nav_items.append(f'<li><a href="{name}">Chapter {i}</a></li>')
    documents.append((f"OEBPS/{name}", xhtml(f"Chapter {i}", sentence())))

assert len(spine) == SPINE_COUNT, len(spine)
opf = f"""<?xml version="1.0" encoding="UTF-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="uid">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="uid">urn:uuid:freeinkbook-issue360-synthetic</dc:identifier>
    <dc:title>Issue 360 Shape Fixture</dc:title>
    <dc:creator>pi</dc:creator>
    <dc:language>en</dc:language>
  </metadata>
  <manifest>
    {chr(10).join(manifest)}
  </manifest>
  <spine>
    {chr(10).join(spine)}
  </spine>
</package>
"""
container = """<?xml version="1.0" encoding="UTF-8"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles>
</container>
"""
nav = f"""<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops">
<head><title>Contents</title></head><body><nav epub:type="toc"><ol>
{chr(10).join(nav_items)}
</ol></nav></body></html>
"""
css = "p.body { margin: 0.3em 0; }\n.hidden { display: none; }\nhr.rule { height: 1px; }\n"

os.makedirs(os.path.dirname(os.path.abspath(OUT)), exist_ok=True)
with zipfile.ZipFile(OUT, "w", compression=zipfile.ZIP_DEFLATED) as z:
    # OCF: mimetype must be first and stored.
    info = zipfile.ZipInfo("mimetype", date_time=(1980, 1, 1, 0, 0, 0))
    info.compress_type = zipfile.ZIP_STORED
    z.writestr(info, "application/epub+zip")
    entries = [
        ("META-INF/container.xml", container),
        ("OEBPS/content.opf", opf),
        ("OEBPS/nav.xhtml", nav),
        ("OEBPS/styles.css", css),
        ("OEBPS/images/issue360.png", issue360_png()),
    ] + documents
    for name, data in entries:
        info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(info, data)

print(f"wrote {OUT}: {SPINE_COUNT} itemrefs, spine 2 visible text {visible_chars} chars")
