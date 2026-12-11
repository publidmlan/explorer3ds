#!/usr/bin/env python3
"""Regenera source/index_html.h a partir de romfs/index.html.

La consola sirve la página desde RomFS, pero también lleva una copia
embebida por si RomFS no está disponible. Tras editar el HTML hay que
volver a ejecutar este script:

    python tools/gen_index.py
"""

from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "romfs" / "index.html"
DST = ROOT / "source" / "index_html.h"


def escape(text: str) -> str:
    return (
        text.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )


def chunks(text: str, limit: int = 100):
    """Agrupa caracteres sin partir una secuencia UTF-8 por la mitad."""
    current = ""
    size = 0
    for ch in text:
        n = len(ch.encode("utf-8"))
        if current and size + n > limit:
            yield current
            current = ""
            size = 0
        current += ch
        size += n
    if current:
        yield current


def main() -> None:
    data = SRC.read_bytes()
    text = data.decode("utf-8")
    lines = [
        "/* Generado desde romfs/index.html por tools/gen_index.py. No editar a mano. */",
        "#pragma once",
        "",
        "static const char INDEX_HTML[] =",
    ]
    for chunk in chunks(text):
        lines.append('    "' + escape(chunk) + '"')
    lines += [
        "    ;",
        "",
        "#define INDEX_HTML_LEN (sizeof(INDEX_HTML) - 1)",
        "",
    ]
    DST.write_text("\n".join(lines), encoding="utf-8")
    print(f"{DST.relative_to(ROOT)}: {len(data)} bytes")


if __name__ == "__main__":
    main()
