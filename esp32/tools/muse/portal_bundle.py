#!/usr/bin/env python3
"""Bundle the configuration page and emit exact CSP hashes for C3 Safari."""

import argparse
import base64
import hashlib
from pathlib import Path


def sha256_source(source: bytes) -> str:
    digest = base64.b64encode(hashlib.sha256(source).digest()).decode("ascii")
    return f"'sha256-{digest}'"


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--header", type=Path, required=True)
    args = parser.parse_args()

    html = (args.source / "portal.html").read_text(encoding="utf-8")
    css = (args.source / "portal.css").read_bytes()
    js = (args.source / "portal.js").read_bytes()
    script_hash = sha256_source(js)
    style_hash = sha256_source(css)
    policy = (
        "default-src 'self'; "
        f"script-src 'self' {script_hash}; "
        f"style-src 'self' {style_hash}; "
        "img-src 'self' blob:; connect-src 'self'; frame-ancestors 'none'"
    )
    imports = '<link rel="stylesheet" href="portal.css"><script src="portal.js" defer></script>'
    style = f'<meta http-equiv="Content-Security-Policy" content="{policy}"><style>{css.decode("utf-8")}</style>'
    script = f'<script type="module">{js.decode("utf-8")}</script>'
    if imports not in html or "</body>" not in html:
        raise SystemExit("portal HTML asset markers changed; update the bundle generator")
    html = html.replace(imports, style)
    html = html.replace("</body>", f"{script}</body>")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(html, encoding="utf-8")
    args.header.write_text(
        "#pragma once\n"
        f"#define PORTAL_SCRIPT_CSP_HASH \"{script_hash}\"\n"
        f"#define PORTAL_STYLE_CSP_HASH \"{style_hash}\"\n",
        encoding="ascii",
    )


if __name__ == "__main__":
    main()
