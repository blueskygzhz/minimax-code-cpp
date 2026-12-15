"""Conformance check: drive the C++ ``mcode`` binary through this SDK.

The Python SDK is language-native, so "aligning" it with the C++ port means the
binary satisfies its exec contract. This script needs no network and no API key:
it runs one Turn, which must fail with the CLI's config error, and asserts the
SDK surfaces it as an ``MCodeRunError`` with the result attached.

    python3 code-sdk-python/tests/conformance_cpp.py <path-to-mcode>
"""

from __future__ import annotations

import asyncio
import os
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src"))

from minimax_code import MCode, MCodeOptions, ThreadOptions
from minimax_code.errors import MCodeRunError


async def check(binary: str) -> None:
    with tempfile.TemporaryDirectory() as workspace:
        env = {key: value for key, value in os.environ.items() if key != "MINIMAX_API_KEY"}
        env["MINIMAX_API_KEY"] = ""
        client = MCode(MCodeOptions(bin=binary, data_dir=os.path.join(workspace, "data"), env=env))
        thread = client.start_thread(ThreadOptions(cwd=workspace))
        try:
            await thread.run("say hello")
        except MCodeRunError as error:
            assert error.status == "failed", error.status
            assert error.category == "config", error.category
            assert error.result is not None, "exec.completed result missing"
            assert error.result["error"]["code"] == "NO_API_KEY", error.result
            assert error.session_id, "session id must be known after the first event"
            print(f"ok: status={error.status} category={error.category} session={error.session_id}")
            return
        raise AssertionError("expected the Run to fail without an API key")


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    asyncio.run(check(sys.argv[1]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
