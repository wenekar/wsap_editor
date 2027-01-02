#!/usr/bin/env python3
"""Generate IDE action enum, table, and manifest from Zed default keymaps and our own actions."""

import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KEYMAPS_DIR = os.path.join(ROOT, "assets", "keymaps")
OUT_H = os.path.join(ROOT, "src", "ide", "actions.h")
OUT_INC = os.path.join(ROOT, "src", "ide", "actions_table.inc")
OUT_MANIFEST = os.path.join(KEYMAPS_DIR, "ide_manifest.json")

# Proprietary or cloud-only namespaces and actions excluded by product scope.
CLOUD_NS = {
    "agent",
    "agents_sidebar",
    "collab_panel",
    "channel_modal",
    "edit_prediction",
    "zeta",
    "onboarding",
    "skill_creator",
}
CLOUD_EXACT = {
    "workspace::FollowNextCollaborator",
    "workspace::Unfollow",
    "editor::DisplayCursorNames",
    "editor::AcceptEditPrediction",
    "editor::AcceptNextLineEditPrediction",
    "editor::AcceptNextWordEditPrediction",
    "editor::NextEditPrediction",
    "editor::PreviousEditPrediction",
    "editor::ShowEditPrediction",
    "editor::ToggleEditPrediction",
    "dev::EditPredictionContextGoBack",
    "dev::EditPredictionContextGoForward",
    "git::GenerateCommitMessage",
    "projects::OpenRemote",
}

# Actions that the default keymaps do not bind. editor-shortcuts.json can.
OWN_ACTIONS = (
    "dev::DiscardPerformanceRecording",
    "dev::StartPerformanceRecording",
    "dev::StopAndSavePerformanceRecording",
    "diagnostics::CheckWorkspace",
    "diagnostics::StopWorkspaceChecks",
    "editor::CopyDiagnosticLocation",
    "editor::CopyDiagnosticMessage",
    "editor::EditBreakpointCondition",
    "editor::EnableLargeFileEditing",
    "editor::RemoveDuplicateLines",
    "editor::RestartLanguageServer",
    "editor::SortLinesAscending",
    "editor::SortLinesDescending",
    "editor::ToggleFoldRecursive",
    "git::OpenCommitGraph",
    "git::OpenLineCommit",
    "git::SearchCommits",
    "git::ShowFileHistory",
    "git::UnstageRange",
    "language_servers::Configure",
    "pane::MoveTabToNextSplit",
    "pane::MoveTabToPreviousSplit",
    "project_search::FindTodoAndFixme",
    "python::ClearConsole",
    "python::CloseConsole",
    "python::DebugFile",
    "python::DebugSelectedTest",
    "python::DebugTestAtCursor",
    "python::DiscoverTests",
    "python::InterruptConsole",
    "python::RerunFailedTests",
    "python::RunFile",
    "python::RunSelectedTest",
    "python::RunSelection",
    "python::RunTestAtCursor",
    "python::RunTestsInFile",
    "python::SelectInterpreter",
    "python::ShowConsole",
    "python::ShowTests",
    "python::StopTests",
    "search::TogglePreserveCase",
    "vim::Decrement",
    "vim::Increment",
    "vim::LineDown",
    "vim::LineUp",
    "vim::PageDown",
    "vim::PageUp",
    "vim::Redo",
    "vim::ScrollDown",
    "vim::ScrollUp",
    "workspace::CopyFileLocation",
    "workspace::OpenRecentFiles",
)

PLAT_BIT = {"linux": 1, "macos": 2, "windows": 4}


def strip_jsonc(text: str) -> str:
    out = []
    i = 0
    n = len(text)
    in_str = False
    while i < n:
        c = text[i]
        if in_str:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
        elif c == '"':
            in_str = True
            out.append(c)
            i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
        else:
            out.append(c)
            i += 1
    return re.sub(r",\s*([}\]])", r"\1", "".join(out))


def action_to_enum(name: str) -> str:
    parts = name.split("::")
    norm = "_".join(re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", p) for p in parts)
    norm = re.sub(r"[^A-Za-z0-9]+", "_", norm).strip("_").upper()
    return f"WSAP_ACT_{norm}"


def camel_to_label(text: str) -> str:
    s = re.sub(r"([a-z0-9])([A-Z])", r"\1 \2", text)
    s = re.sub(r"_+", " ", s)
    return s.strip()


ACTION_VERBS = {
    "dev::StopAndSavePerformanceRecording": "Stop and Save Performance Recording",
    "python::RunSelection": "Run Selection or Line in Python Console",
    "python::ShowConsole": "Show Python Console",
    "python::RunFile": "Run File",
    "python::DebugTestAtCursor": "Debug Test at Cursor",
    "python::RunTestAtCursor": "Run Test at Cursor",
    "python::RunTestsInFile": "Run Tests in File",
    "python::DebugFile": "Debug File",
    "python::SelectInterpreter": "Select Interpreter",
    "project_panel::NewSearchInDirectory": "Search in Directory",
    "project_search::FindTodoAndFixme": "Find TODO and FIXME",
    "project_search::SearchInNew": "Open Search Results in Editor Tab",
}


def action_to_label(name: str) -> str:
    ns, verb = name.split("::", 1) if "::" in name else ("app", name)
    ns_label = camel_to_label(ns).title()
    verb_label = ACTION_VERBS.get(name) or camel_to_label(verb)
    return f"{ns_label}: {verb_label}"


def main() -> int:
    os.makedirs(os.path.dirname(OUT_H), exist_ok=True)
    actions = {}
    for plat in ("linux", "macos", "windows"):
        path = os.path.join(KEYMAPS_DIR, f"default-{plat}.json")
        with open(path, "r", encoding="utf-8") as f:
            data = json.loads(strip_jsonc(f.read()))
        for sec in data:
            ctx = sec.get("context", "")
            for key, val in sec.get("bindings", {}).items():
                if val is None:
                    continue
                if isinstance(val, list):
                    name = val[0]
                    arg = val[1] if len(val) > 1 else None
                else:
                    name = val
                    arg = None
                entry = actions.setdefault(
                    name,
                    {
                        "name": name,
                        "namespace": name.split("::", 1)[0] if "::" in name else "app",
                        "platforms": 0,
                        "contexts": set(),
                        "sample_bindings": {},
                        "has_arg": False,
                    },
                )
                entry["platforms"] |= PLAT_BIT[plat]
                if ctx:
                    entry["contexts"].add(ctx)
                entry["sample_bindings"].setdefault(plat, key)
                if arg is not None:
                    entry["has_arg"] = True

    for name in OWN_ACTIONS:
        actions.setdefault(name, {
            "name": name,
            "namespace": name.split("::", 1)[0],
            "platforms": sum(PLAT_BIT.values()),
            "contexts": set(),
            "sample_bindings": {},
            "has_arg": False,
        })

    ide_names = sorted(
        a for a in actions
        if a.split("::", 1)[0] not in CLOUD_NS and a not in CLOUD_EXACT
    )
    excluded_names = sorted(
        a for a in actions
        if a.split("::", 1)[0] in CLOUD_NS or a in CLOUD_EXACT
    )

    seen_enums = {}
    for name in ide_names:
        enum_id = action_to_enum(name)
        if enum_id in seen_enums:
            print(f"Enum collision: {name} and {seen_enums[enum_id]} -> {enum_id}", file=sys.stderr)
            return 1
        seen_enums[enum_id] = name

    manifest = {
        "source": "zed-industries/zed default-{linux,macos,windows}.json",
        "total_union": len(actions),
        "ide_count": len(ide_names),
        "excluded_count": len(excluded_names),
        "ide_actions": [
            {
                "enum": action_to_enum(n),
                "name": n,
                "label": action_to_label(n),
                "namespace": actions[n]["namespace"],
                "platforms": [p for p, b in PLAT_BIT.items() if actions[n]["platforms"] & b],
                "has_arg": actions[n]["has_arg"],
                "sample_bindings": actions[n]["sample_bindings"],
                "contexts": sorted(actions[n]["contexts"]),
            }
            for n in ide_names
        ],
        "excluded_actions": excluded_names,
    }
    with open(OUT_MANIFEST, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")

    header_lines = [
        "/* Generated by tools/gen_actions.py from assets/keymaps/default-*.json.",
        " * Do not edit by hand; rerun tools/gen_actions.py after updating keymaps. */",
        "",
        "#ifndef WSAP_IDE_ACTIONS_H",
        "#define WSAP_IDE_ACTIONS_H",
        "",
        "#include <stdbool.h>",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "/* Platform availability bit flags matching Zed default keymaps. */",
        "#define WSAP_ACT_PLAT_LINUX   (1u << 0)",
        "#define WSAP_ACT_PLAT_MACOS   (1u << 1)",
        "#define WSAP_ACT_PLAT_WINDOWS (1u << 2)",
        "",
        "/* Action identifiers covering every non-proprietary IDE action in Zed keymaps. */",
        "typedef enum wsap_action_id {",
        "    WSAP_ACT_NONE = 0,",
    ]
    for name in ide_names:
        header_lines.append(f"    {action_to_enum(name)},")
    header_lines.extend([
        "    WSAP_ACT_COUNT",
        "} wsap_action_id;",
        "",
        "/* Immutable metadata for one registered IDE action. */",
        "typedef struct wsap_action_info {",
        "    wsap_action_id id;",
        "    const char *name;",
        "    const char *label;",
        "    const char *ns;",
        "    uint8_t platforms;",
        "    bool has_arg;",
        "} wsap_action_info;",
        "",
        "/* Returns metadata for id, or NULL when id is WSAP_ACT_NONE or out of range. */",
        "const wsap_action_info *wsap_action_get(wsap_action_id id);",
        "",
        "/* Looks up an IDE action ID by canonical Zed name (case-sensitive). Returns",
        " * WSAP_ACT_NONE when name is NULL, empty, or not an IDE action. */",
        "wsap_action_id wsap_action_find(const char *name);",
        "",
        "/* Returns true when name is one of the intentionally excluded cloud/proprietary",
        " * Zed actions listed in assets/keymaps/ide_manifest.json. */",
        "bool wsap_action_is_excluded(const char *name);",
        "",
        "/* Returns the number of registered IDE actions (excluding WSAP_ACT_NONE). */",
        "size_t wsap_action_count(void);",
        "",
        "/* Returns the immutable table of all registered IDE actions (length wsap_action_count()). */",
        "const wsap_action_info *wsap_action_all(void);",
        "",
        "/* Returns the number of excluded proprietary/cloud actions recorded for keymap validation. */",
        "size_t wsap_action_excluded_count(void);",
        "",
        "/* Returns the NUL-terminated array of excluded action names. */",
        "const char *const *wsap_action_excluded_names(void);",
        "",
        "#endif /* WSAP_IDE_ACTIONS_H */",
        "",
    ])
    with open(OUT_H, "w", encoding="utf-8") as f:
        f.write("\n".join(header_lines))

    inc_lines = [
        "/* Generated by tools/gen_actions.py from assets/keymaps/default-*.json. */",
        "",
        "static const wsap_action_info WSAP_ACTION_TABLE[] = {",
    ]
    for name in ide_names:
        e = actions[name]
        enum_id = action_to_enum(name)
        label = action_to_label(name).replace("\\", "\\\\").replace('"', '\\"')
        ns = e["namespace"]
        plats = e["platforms"]
        has_arg = "true" if e["has_arg"] else "false"
        inc_lines.append(
            f'    {{ {enum_id}, "{name}", "{label}", "{ns}", {plats}u, {has_arg} }},'
        )
    inc_lines.extend([
        "};",
        "",
        "static const char *const WSAP_ACTION_EXCLUDED[] = {",
    ])
    for name in excluded_names:
        inc_lines.append(f'    "{name}",')
    inc_lines.extend([
        "    NULL,",
        "};",
        "",
    ])
    with open(OUT_INC, "w", encoding="utf-8") as f:
        f.write("\n".join(inc_lines))

    print(f"Generated {len(ide_names)} IDE actions and {len(excluded_names)} excluded actions.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
