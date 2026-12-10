"""gamecap-server: receives uploaded sessions, checks and stores them, and
converts finished ones to the Lumine2-data layout.

    gamecap-server --data /srv/gamecap [--host 0.0.0.0] [--port 8080]
"""

from __future__ import annotations

import argparse
import logging
from pathlib import Path

import uvicorn

from .app import create_app
from .jobs import default_workers


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", type=Path, required=True, help="directory to store sessions in")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--export-dir", type=Path, help="where Lumine2-format exports go (default: <data>/exports/lumine)")
    ap.add_argument("--no-export", action="store_true", help="store and check sessions only, do not convert them")
    ap.add_argument(
        "--no-partial-export",
        action="store_true",
        help="export a session only when it is complete, not segment by segment while it arrives",
    )
    ap.add_argument(
        "--workers",
        type=int,
        default=default_workers(),
        help="sessions whose newly arrived segments are exported at the same time (default: %(default)s)",
    )
    ap.add_argument(
        "--finish-workers",
        type=int,
        default=1,
        help="complete sessions that are checked and joined into one file at the same time (default: %(default)s)",
    )
    ap.add_argument(
        "--min-free-gb",
        type=float,
        default=5.0,
        help="refuse uploads, and hold back exports, while less than this much disk space is free (default: %(default)s)",
    )
    args = ap.parse_args()

    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(name)s %(message)s")
    export_dir = None if args.no_export else (args.export_dir or args.data / "exports" / "lumine")
    app = create_app(
        args.data,
        export_dir,
        workers=args.workers,
        finish_workers=args.finish_workers,
        partial=not args.no_partial_export,
        min_free_bytes=int(args.min_free_gb * (1 << 30)),
    )
    uvicorn.run(app, host=args.host, port=args.port, log_level="info")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
