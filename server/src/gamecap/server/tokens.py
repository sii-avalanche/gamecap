"""Who may upload, and under which name.

The tokens are kept in one JSON file that is meant to be read and edited by
hand:

    {
      "tokens": [
        {"token": "gc_...", "nickname": "", "enabled": true, "created": "2026-12-11", "note": ""}
      ]
    }

A token says who is uploading. The nickname is what that person calls
themselves: the recorder sends it along, and the file follows it. An entry
with "enabled": false, or one that was removed, is refused. A refusal says
why in "code", so that the recorder can tell its user in their language.

The file is read again whenever it has changed, so an edit takes effect
without restarting the server. The token itself is never written anywhere
else; sessions and exports carry the nickname and a short id made from the
token.
"""

from __future__ import annotations

import hashlib
import json
import logging
import os
import secrets
import threading
import time
import unicodedata
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import unquote

from .storage import StorageError

log = logging.getLogger("gamecap.server")

MAX_NICKNAME = 40


class Unauthorized(StorageError):
    status = 401


class Forbidden(StorageError):
    status = 403


@dataclass(frozen=True)
class Contributor:
    id: str
    nickname: str

    def as_dict(self) -> dict:
        return {"id": self.id, "nickname": self.nickname}


def contributor_id(token: str) -> str:
    """A short name for a token that does not give the token away."""
    return hashlib.sha256(token.encode("utf-8")).hexdigest()[:8]


def clean_nickname(raw: str | None) -> str:
    """The nickname as sent in a header: percent-encoded UTF-8. Control
    characters are dropped and runs of blanks become one."""
    text = unquote(raw or "", errors="replace")
    text = "".join(" " if c.isspace() else c for c in text if c.isspace() or unicodedata.category(c)[0] != "C")
    return " ".join(text.split())[:MAX_NICKNAME].strip()


def new_token() -> str:
    return "gc_" + secrets.token_urlsafe(24)


def _entries(document) -> list[dict]:
    found = document.get("tokens") if isinstance(document, dict) else document
    if not isinstance(found, list) or not all(isinstance(e, dict) for e in found):
        raise ValueError('expected {"tokens": [{"token": "...", ...}, ...]}')
    for entry in found:
        if not isinstance(entry.get("token"), str) or not entry["token"].strip():
            raise ValueError('every entry needs a "token"')
    return found


def read_file(path: Path):
    """Returns the file's content as it is, an empty list of tokens when
    there is no file yet."""
    try:
        text = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return {"tokens": []}
    document = json.loads(text) if text.strip() else {"tokens": []}
    _entries(document)
    return document


def write_file(path: Path, document) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    # Readable by the server's user only: whoever reads it can upload as anyone.
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(json.dumps(document, ensure_ascii=False, indent=2) + "\n")
    tmp.replace(path)


def add_tokens(path: Path, count: int = 1, note: str = "") -> list[str]:
    document = read_file(path)
    made = [new_token() for _ in range(count)]
    for token in made:
        _entries(document).append(
            {"token": token, "nickname": "", "enabled": True, "created": time.strftime("%Y-%m-%d"), "note": note}
        )
    write_file(path, document)
    return made


def set_enabled(path: Path, which: str, enabled: bool) -> dict:
    """`which` is a token, the short id of one, or a nickname only one token has."""
    document = read_file(path)
    entries = _entries(document)
    found = [e for e in entries if which in (e["token"], contributor_id(e["token"]))] or [
        e for e in entries if e.get("nickname") == which
    ]
    if len(found) != 1:
        raise ValueError(f"{which!r} names {len(found)} tokens; give the token or its id")
    found[0]["enabled"] = enabled
    write_file(path, document)
    return found[0]


class Tokens:
    def __init__(self, path: Path):
        self.path = Path(path)
        self._lock = threading.Lock()
        self._seen: tuple[int, int] | None = None
        self._document = {"tokens": []}
        if not self.path.exists():
            write_file(self.path, self._document)
            log.info("%s created; add tokens with: gamecap-server token add --tokens %s", self.path, self.path)
        # A file that cannot be read stops the server here, not at the
        # first upload.
        self._document = read_file(self.path)
        self._seen = self._stat()

    def _stat(self) -> tuple[int, int] | None:
        try:
            st = self.path.stat()
        except OSError:
            return None
        return st.st_mtime_ns, st.st_size

    def _refresh(self) -> None:
        """Reads the file again when it has changed. Caller holds the lock."""
        seen = self._stat()
        if seen == self._seen:
            return
        self._seen = seen
        try:
            self._document = read_file(self.path)
        except (OSError, ValueError) as err:
            # Probably half-way through an edit. The tokens read before stay
            # in force until the file reads well again.
            log.warning("%s cannot be read (%s); still using the tokens read before", self.path, err)

    def _find(self, token: str) -> dict:
        if not token:
            raise Unauthorized("a token is required: set it in the recorder's settings", code="token_required")
        for entry in _entries(self._document):
            # Compared in constant time, like any secret.
            if secrets.compare_digest(entry["token"].strip().encode("utf-8"), token.encode("utf-8")):
                if entry.get("enabled", True) is False:
                    raise Forbidden("this token has been turned off", code="token_disabled")
                return entry
        raise Unauthorized("unknown token", code="token_unknown")

    def check(self, token: str) -> Contributor:
        """Who the token belongs to. Raises when it may not upload."""
        with self._lock:
            self._refresh()
            entry = self._find(token)
            return Contributor(contributor_id(token), str(entry.get("nickname") or ""))

    def named(self, token: str, nickname: str) -> tuple[Contributor, bool]:
        """Like check(), and the token's nickname becomes `nickname` when
        one is given. Returns whether the nickname changed."""
        with self._lock:
            self._refresh()
            entry = self._find(token)
            current = str(entry.get("nickname") or "")
            if not nickname and not current:
                raise Forbidden("a nickname is required: set it in the recorder's settings", code="nickname_required")
            changed = bool(nickname) and nickname != current
            if changed:
                entry["nickname"] = nickname
                write_file(self.path, self._document)
                self._seen = self._stat()
                log.info("token %s: nickname %r -> %r", contributor_id(token), current, nickname)
            return Contributor(contributor_id(token), nickname or current), changed
