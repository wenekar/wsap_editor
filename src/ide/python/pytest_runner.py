"""Collect pytest cases or report outcomes to the editor."""

import ast
import json
import os
import reprlib
import sys
import tokenize
from itertools import islice

_debug = sys.argv[2] == "debug"
if not _debug:
    # Keep pytest's capture and user output separate from protocol messages.
    _events = os.fdopen(os.dup(1), "w", encoding="utf-8", newline="\n", buffering=1)
    with open(os.devnull, "w") as _sink:
        os.dup2(_sink.fileno(), 1)
        os.dup2(_sink.fileno(), 2)


def _send(**fields):
    if _debug:
        if fields.get("message"):
            print(fields["message"], file=sys.stderr)
        return
    if "message" in fields:
        fields["message"] = fields["message"].replace("\0", "\\0")
    _events.write(json.dumps(fields, separators=(",", ":")) + "\n")


def _enclosing(path, line):
    """Return definition ranges, including decorators, that enclose the caret."""
    try:
        with tokenize.open(path) as source:
            tree = ast.parse(source.read(), filename=path)
    except (SyntaxError, UnicodeError):
        # Let pytest report the collection error and the original location.
        return []
    result = []
    for node in ast.walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            start = min((d.lineno for d in node.decorator_list), default=node.lineno)
            if start <= line <= node.end_lineno:
                result.append((start, node.lineno))
    return result


def _reason(report):
    if report.skipped:
        reason = getattr(report, "wasxfail", "") or report.longrepr
        return str(reason[-1] if isinstance(reason, tuple) else reason)[-2048:]
    if not report.failed:
        return ""
    sections = [report.longreprtext[-8192:]]
    for title, body in report.sections:
        if body:
            sections.append((title + "\n" + body[-2048:])[-2304:])
    return "\n".join(sections)[:12288].strip()


def _line(report):
    location = getattr(report, "location", None)
    return location[1] + 1 if location and location[1] is not None else 1


class _Preview(reprlib.Repr):
    """Bound built-in values without invoking a parameter's custom representation."""

    def repr1(self, value, level):
        kind = type(value)
        if kind is dict:
            if not level and value:
                return "{...}"
            # reprlib sorts keys, which can call user-defined comparisons.
            pieces = [self.repr1(k, level - 1) + ": " + self.repr1(v, level - 1)
                      for k, v in islice(value.items(), self.maxdict)]
            if len(value) > self.maxdict:
                pieces.append("...")
            return "{" + ", ".join(pieces) + "}"
        if value is None or kind in (bool, int, float, complex, str, bytes, tuple, list):
            return super().repr1(value, level)
        return f"<{kind.__name__}>"


_preview = _Preview()
_preview.maxlevel = 3
_preview.maxstring = 128


def _parameters(item):
    """Show the inputs even when a test supplies descriptive IDs."""
    params = getattr(getattr(item, "callspec", None), "params", None)
    if not params:
        return ""
    parts = []
    for name, value in params.items():
        if len(parts) == 16:
            parts.append("...")
            break
        try:
            text = _preview.repr(value)
        except Exception:
            text = "<unavailable>"
        parts.append(f"{name}={text}"[:160].replace("\n", "\\n").replace("\r", "\\r"))
    return "\n".join(parts).replace("\0", "\\0")


class _Selection:
    def __init__(self, path, line, ids, case):
        self.path = path
        self.line = line
        self.ids = ids
        self.case = case
        self.message = ""

    def pytest_configure(self, config):
        self.root = str(config.rootpath)
        # Passing a file on the command line can switch to a nested pytest.ini
        # and change node IDs. Narrow collection after pytest resolves the project.
        if self.case and self.case["project"]:
            config.args[:] = [self.path]
        # An xdist worker would collect its own unfiltered list without this plugin.
        if (self.line or self.ids is not None) and hasattr(config.option, "dist"):
            config.option.dist = "no"
            config.option.numprocesses = 0

    def pytest_collection_finish(self, session):
        if not self.line and self.ids is None:
            return
        items = session.items
        spans = _enclosing(self.path, self.line) if self.line else []
        selected, excluded = [], []
        for item in items:
            if self.ids is not None:
                match = item.nodeid in self.ids
            else:
                match = any(lo <= _line(item) <= hi for lo, hi in spans)
            (selected if match else excluded).append(item)
        # A custom ID can survive edits to the parameters it names.
        if self.case and (len(selected) != 1 or
                          ("params" in self.case and _parameters(selected[0]) != self.case["params"])):
            self.message = "The test ID or parameters changed, or the ID is ambiguous. Discover tests again."
            excluded.extend(selected)
            selected = []
        elif self.ids is not None and len(selected) != len(self.ids):
            self.message = "Some failed test IDs no longer exist. Discover tests again."
        if excluded:
            session.config.hook.pytest_deselected(items=excluded)
        items[:] = selected


class _Reporter(_Selection):
    def __init__(self, path, line, ids, case, target):
        super().__init__(path, line, ids, case)
        self.discover = target == "discover"
        self.pending = {}
        self.metadata = {}
        self.errors = 0

    def pytest_collection_finish(self, session):
        super().pytest_collection_finish(session)
        items = session.items
        _send(event="collected", count=len(items))
        for item in items:
            details = {}
            if not self.path:
                details["path"] = item.path.as_posix()
            params = self.case.get("params") if self.case else _parameters(item)
            if params:
                details["params"] = params
            if self.discover:
                _send(event="test", id=item.nodeid, line=_line(item), status="discovered",
                      message="", **details)
            elif details:
                self.metadata[item.nodeid] = details

    def pytest_collectreport(self, report):
        if report.failed:
            self.errors += 1
            path = self.path or os.path.join(self.root, str(report.fspath))
            message, lineno = _reason(report), 1
            try:
                with tokenize.open(path) as source:
                    ast.parse(source.read(), filename=path)
            except SyntaxError as exc:
                lineno = exc.lineno or 1
                message = f"{os.path.basename(path)}:{lineno}  {exc.msg}"
            except (OSError, UnicodeError):
                pass
            _send(event="collection", id=report.nodeid or os.path.basename(path),
                  path=path.replace(os.sep, "/"), line=lineno, status="failed", message=message, ms=0)

    def pytest_runtest_logreport(self, report):
        case = self.pending.setdefault(report.nodeid, {
            "id": report.nodeid, "line": _line(report), "status": "passed",
            "message": "", "ms": 0.0,
        })
        case["ms"] += report.duration * 1000
        if report.failed:
            crash = getattr(report.longrepr, "reprcrash", None)
            path = getattr(crash, "path", None)
            source = self.path or self.metadata.get(report.nodeid, {}).get("path")
            if path and source and os.path.normcase(os.path.abspath(path)) == os.path.normcase(os.path.abspath(source)):
                case["line"] = max(1, crash.lineno)
        if report.failed or (report.skipped and case["status"] != "failed"):
            case["status"] = "failed" if report.failed else "skipped"
            case["message"] = _reason(report)
        if report.when == "teardown":
            self.pending.pop(report.nodeid)
            _send(event="test", **case, **self.metadata.pop(report.nodeid, {}))

    def pytest_internalerror(self, excrepr):
        self.message = str(excrepr)[-2048:]


def _run():
    try:
        import pytest
    except ImportError as exc:
        _send(event="error", message=f"Install pytest in the selected interpreter. {exc}")
        return 4
    path, target = sys.argv[1:3]
    # An explicit directory overrides testpaths in the project's pytest configuration.
    args = ["--color=no", "--tb=short"]
    ids, line, case = None, 0, None
    if target in ("case", "debug"):
        case = json.loads(sys.argv[3]) if _debug else json.load(sys.stdin.buffer)
        ids = {case["id"]}
    elif target == "-1":
        ids = set(json.load(sys.stdin.buffer))
    elif target == "discover":
        line = int(sys.argv[3])
        args.append("--collect-only")
    else:
        line = int(target)
    if path and not (case and case["project"]):
        args.append(path)
    if _debug:
        selector = _Selection(path, line, ids, case)
        result = int(pytest.main([*args, "-s"], plugins=[selector]))
        if selector.message:
            print(selector.message, file=sys.stderr)
        return result
    reporter = _Reporter(path, line, ids, case, target)
    result = int(pytest.main(args, plugins=[reporter]))
    message = reporter.message
    if not message and result == 5:
        message = "No test at the cursor" if line > 0 else "No tests collected"
    if not message and result > 1 and not reporter.errors:
        message = f"pytest exited with code {result}. Check the project's pytest configuration."
    _send(event="finished", message=message)
    return result


try:
    sys.exit(_run())
except Exception as exc:
    _send(event="error", message=f"{type(exc).__name__}  {exc}"[:2048])
    sys.exit(3)
