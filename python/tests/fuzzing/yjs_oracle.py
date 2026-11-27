from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

ORACLE = Path(__file__).with_name("node") / "oracle.mjs"
# python/tests/fuzzing/node/oracle.mjs -> repo root
YJS = ORACLE.parents[4] / "tests" / "differential" / "node_modules" / "yjs" / "dist" / "yjs.mjs"


def unavailable_reason() -> str | None:
    """Why the oracle cannot run here, or None when it can. Wheel tests on a bare runner skip."""
    if shutil.which("node") is None:
        return "node is not installed"
    if not YJS.exists():
        return f"yjs is not vendored at {YJS}"
    return None


class YjsOracle:
    """One long-lived node process holding Yjs documents, spoken to over JSON lines.

    Text is checked against Yjs rather than pycrdt: Yrs counts text positions in UTF-8 bytes, so it
    disagrees with Yjs on any non-ASCII edit. The oracle runs the same operations as the document it
    mirrors, because a split inside a surrogate pair only exists after a local edit.
    """

    def __init__(self) -> None:
        self._process = None
        self._start()

    def _start(self) -> None:
        node = shutil.which("node")
        if node is None:
            raise RuntimeError("node is required for the Yjs oracle")
        self._process = subprocess.Popen(
            [node, str(ORACLE)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
            bufsize=1,
        )

    def _call(self, **request) -> dict:
        assert self._process.stdin is not None and self._process.stdout is not None
        self._process.stdin.write(json.dumps(request) + "\n")
        self._process.stdin.flush()
        while True:
            line = self._process.stdout.readline()
            if line == "":
                raise RuntimeError("the Yjs oracle exited")
            if line.startswith("@"):
                break
        response = json.loads(line[1:])
        if "error" in response:
            raise RuntimeError(f"the Yjs oracle failed: {response['error']}")
        return response

    def reset(self, docs: list[tuple[int, bool]]) -> None:
        # Client ids must be new in every reset: yjs keeps the ids it has seen in a module-level
        # registry, so reusing one makes it silently reassign a random id and pollute the document.
        self._call(cmd="reset", docs=[list(doc) for doc in docs])

    def apply(self, doc: int, update: bytes) -> None:
        self._call(cmd="apply", doc=doc, update=update.hex())

    def insert(self, doc: int, index: int, value: str, attributes) -> None:
        self._call(cmd="insert", doc=doc, index=index, value=value, attrs=attributes)

    def delete(self, doc: int, index: int, length: int) -> None:
        self._call(cmd="delete", doc=doc, index=index, length=length)

    def format(self, doc: int, index: int, length: int, attributes) -> None:
        self._call(cmd="format", doc=doc, index=index, length=length, attrs=attributes)

    def insert_embed(self, doc: int, index: int, value, attributes) -> None:
        self._call(
            cmd="insert_embed", doc=doc, index=index, value=value, attrs=attributes
        )

    def sync(self, doc: int, source: int, delta: bool) -> None:
        self._call(cmd="sync", doc=doc, **{"from": source}, delta=delta)

    def array_insert(self, doc: int, index: int, values: list) -> None:
        self._call(cmd="array_insert", doc=doc, index=index, values=values)

    def array_delete(self, doc: int, index: int, length: int) -> None:
        self._call(cmd="array_delete", doc=doc, index=index, length=length)

    def array(self, doc: int) -> list:
        return json.loads(self._call(cmd="array", doc=doc)["json"])

    def text(self, doc: int, root: str = "text") -> dict:
        response = self._call(cmd="text", doc=doc, root=root)
        return {
            "text": bytes.fromhex(response["text"]).decode(),
            "delta": json.loads(response["delta"]),
            "length": response["length"],
            "state": bytes.fromhex(response["state"]),
            "sv": bytes.fromhex(response["sv"]),
        }

    def map(self, doc: int) -> dict:
        return json.loads(self._call(cmd="map", doc=doc)["json"])

    def state(self, doc: int) -> tuple[bytes, bytes]:
        response = self._call(cmd="state", doc=doc)
        return bytes.fromhex(response["state"]), bytes.fromhex(response["sv"])

    def close(self) -> None:
        if self._process is None:
            return
        if self._process.stdin is not None:
            self._process.stdin.close()
        self._process.wait(timeout=10)
        self._process = None

    def __enter__(self) -> YjsOracle:
        return self

    def __exit__(self, *exc_info) -> None:
        self.close()
