#!/usr/bin/env python3
"""Generate the pinned MSC 1.3.0 bulk timeout policy without editing the dependency."""
import argparse
import hashlib
from pathlib import Path

SOURCE_SHA256 = "20bca65a326e3c0ac13569734ff98d39ad0c7565a718fd28e2eb65f5a5e1f21c"
BULK_TIMEOUT_MS = 30000


def patch(source):
    if hashlib.sha256(source.encode()).hexdigest() != SOURCE_SHA256:
        raise ValueError("Pinned MSC 1.3.0 source changed; review the bulk timeout policy")
    start = source.index("\nesp_err_t msc_bulk_transfer(")
    end = source.index("\nesp_err_t msc_control_transfer(", start)
    bulk = source[start:end]
    old = "    xfer->timeout_ms = 5000;"
    if bulk.count(old) != 1:
        raise ValueError("Pinned MSC bulk timeout changed; review the project patch")
    return source[:start] + bulk.replace(old, f"    xfer->timeout_ms = {BULK_TIMEOUT_MS};", 1) + source[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    result = patch(args.source.read_text())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_text() != result:
        args.output.write_text(result)


if __name__ == "__main__":
    main()
