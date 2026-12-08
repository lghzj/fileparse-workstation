"""P1.1 local plugin runner.

The workstation writes one JSON object to stdin:

    {"source": "...", "tableName": "...", "cursorFrom": {...} | null,
     "pluginPath": ".../parser.py"}

The plugin's `execute(source, context)` result is printed to stdout as a single
JSON object. Any failure is reported on stderr as `ERROR_CODE: message` with a
non-zero exit code, which the host maps to a stop state.
"""

import importlib.util
import json
import sys


def _error_code(message: str) -> str:
    head = message.split(":", 1)[0].strip()
    if head and head.replace("_", "").isalnum() and head.isupper():
        return head
    return "PLUGIN_EXEC_FAILED"


def main() -> int:
    try:
        payload = json.load(sys.stdin)
        plugin_path = payload["pluginPath"]
        spec = importlib.util.spec_from_file_location("ifsp_local_plugin", plugin_path)
        if spec is None or spec.loader is None:
            raise RuntimeError("cannot load plugin module")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        execute = getattr(module, "execute", None)
        if not callable(execute):
            raise RuntimeError("parser.py must define execute(source, context)")
        context = {
            "tableName": payload.get("tableName"),
            "cursorFrom": payload.get("cursorFrom"),
        }
        result = execute(payload["source"], context)
        if isinstance(result, str):
            json.loads(result)
            sys.stdout.write(result)
        else:
            sys.stdout.write(
                json.dumps(result, ensure_ascii=False, separators=(",", ":"))
            )
        return 0
    except Exception as exc:  # noqa: BLE001 - the host needs every failure
        message = str(exc) or exc.__class__.__name__
        sys.stderr.write(f"{_error_code(message)}: {message}\n")
        return 1


if __name__ == "__main__":
    sys.exit(main())
