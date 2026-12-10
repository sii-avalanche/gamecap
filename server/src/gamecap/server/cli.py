"""gamecap-server: receives uploaded sessions, checks and stores them, and
converts finished ones to the Lumine2-data layout.

    gamecap-server --data /srv/gamecap [--host 0.0.0.0] [--port 8080]

To take uploads only from people who were given a token:

    gamecap-server token add --tokens /srv/gamecap/tokens.json     prints a new token
    gamecap-server --data /srv/gamecap --tokens /srv/gamecap/tokens.json
"""

from __future__ import annotations

import argparse
import logging
import sys
from pathlib import Path

import uvicorn

from .app import create_app
from .jobs import default_workers
from . import tokens as tk


def token_main(argv: list[str]) -> int:
    """gamecap-server token add | list | disable | enable"""
    ap = argparse.ArgumentParser(prog="gamecap-server token", description="Manage the tokens file.")
    sub = ap.add_subparsers(dest="action", required=True)

    def command(name: str, help: str) -> argparse.ArgumentParser:
        p = sub.add_parser(name, help=help)
        p.add_argument("--tokens", type=Path, required=True, help="the tokens file")
        return p

    add = command("add", "make new tokens and print them")
    add.add_argument("-n", "--count", type=int, default=1, help="how many (default: 1)")
    add.add_argument("--note", default="", help="a note kept with the tokens, such as who they are for")
    command("list", "show every token with its nickname")
    for name, help in (("disable", "refuse a token from now on"), ("enable", "accept a disabled token again")):
        command(name, help).add_argument("which", help="the token, its id, or a nickname only one token has")
    args = ap.parse_args(argv)

    try:
        if args.action == "add":
            for token in tk.add_tokens(args.tokens, max(1, args.count), args.note):
                print(token)
        elif args.action == "list":
            for entry in tk.read_file(args.tokens)["tokens"]:
                state = "on " if entry.get("enabled", True) is not False else "off"
                print(
                    f"{tk.contributor_id(entry['token'])}  {state}  {entry['token']}  "
                    f"{entry.get('nickname') or '(not used yet)'}  {entry.get('note') or ''}".rstrip()
                )
        else:
            entry = tk.set_enabled(args.tokens, args.which, args.action == "enable")
            name = entry.get("nickname") or "(not used yet)"
            print(f"{tk.contributor_id(entry['token'])} {name}: {'accepted' if args.action == 'enable' else 'refused'} from now on")
    except (OSError, ValueError) as err:
        print(f"{args.tokens}: {err}", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    if sys.argv[1:2] == ["token"]:
        return token_main(sys.argv[2:])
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
    ap.add_argument(
        "--tokens",
        type=Path,
        help="take uploads only with a token from this file (made if missing; see 'gamecap-server token --help')",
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
        tokens_file=args.tokens,
    )
    uvicorn.run(app, host=args.host, port=args.port, log_level="info")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
