#!/usr/bin/env python3
"""Generates the delegated-task tool texts of the C++ port from the reference.

The five `task*` descriptions live in packages/agent-tools/src/desktop/
builtin-defs.ts; the big one is a template literal that interpolates
roleDirectoryText() (packages/shared/src/subagent-roles.ts) and two sentences.
Copying them by hand is how a byte drifts, so they are expanded here and emitted
as C++ raw string literals.
"""
import re
import sys

ROOT = "/data/bingochen/minimax-code"
DEFS = ROOT + "/packages/agent-tools/src/desktop/builtin-defs.ts"
ROLES = ROOT + "/packages/shared/src/subagent-roles.ts"
OUT = "/data/bingochen/minimax-code-cpp/src/agent-modules/subagent/task_description.cc"


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def template(source, name):
    marker = source.index("const " + name + " ")
    start = source.index("`", source.index("=", marker)) + 1
    end = start
    while True:
        end = source.index("`", end)
        # Ignore escaped backticks; only an even backslash run can close the template.
        backslashes = 0
        cursor = end - 1
        while cursor >= start and source[cursor] == "\\":
            backslashes += 1
            cursor -= 1
        if backslashes % 2 == 0 and source.startswith(";", end + 1):
            return source[start:end]
        end += 1


def unescape(text):
    return text.replace("\\`", "`").replace('\\"', '"').replace("\\'", "'")


def literal_after(source, needle):
    """The string literal value that follows `needle`, joined across concatenation."""
    start = source.index(needle) + len(needle)
    end = source.index("\n", start)
    chunk = source[start:end]
    while chunk.rstrip().endswith(("+", "(")) or (
        chunk.rstrip().endswith("'") and chunk.rstrip().endswith("+ '")
    ):
        start = end + 1
        end = source.index("\n", start)
        chunk = chunk.rstrip() + " " + source[start:end].strip()
    parts = re.findall(r"""(?:'((?:[^'\\]|\\.)*)'|"((?:[^"\\]|\\.)*)")""", chunk)
    return unescape("".join(a or b for a, b in parts))


def roles_text():
    source = read(ROLES)
    body = source[source.index("export const SUBAGENT_ROLES = {") : source.index("} as const satisfies")]
    pairs = re.findall(r"^\s{2}(\w+): \{\s*whenToUse:\s*\n?\s*'([^']*)',", body, re.M)
    if len(pairs) != 3:
        sys.exit("could not read SUBAGENT_ROLES: %r" % (pairs,))
    return "\n".join("- %s — %s" % (name, text) for name, text in pairs)


def main():
    defs = read(DEFS)
    text = template(defs, "LOCAL_TASK_TOOL_DESCRIPTION")
    text = text.replace("${roleDirectoryText()}", roles_text())
    text = text.replace("${TASK_NEW_SESSION_SENTENCE}", template(defs, "TASK_NEW_SESSION_SENTENCE"))
    text = text.replace(
        "${TASK_REACH_SESSION_SENTENCE}", template(defs, "TASK_REACH_SESSION_SENTENCE")
    )
    # A template literal escapes its own backtick; the runtime string has none.
    text = unescape(text)
    if "${" in text:
        sys.exit("unexpanded interpolation left in the description")

    append = unescape(template(defs, "LOCAL_TASK_APPEND_TOOL_DESCRIPTION"))
    if "${" in append:
        sys.exit("unexpanded interpolation left in the append description")

    query = literal_after(defs, "name: 'task_query',\n  executionMode: 'parallel',\n  description:\n    ")
    output = literal_after(defs, "name: 'task_output',\n  executionMode: 'parallel',\n  description:\n    ")
    stop = literal_after(defs, "name: 'task_stop',\n  executionMode: 'sequential',\n  description:\n    ")

    descriptions = [
        ("TaskToolDescription", "TASK_DESC", text),
        ("TaskAppendToolDescription", "TASK_APPEND_DESC", append),
        ("TaskQueryToolDescription", "TASK_QUERY_DESC", query),
        ("TaskOutputToolDescription", "TASK_OUTPUT_DESC", output),
        ("TaskStopToolDescription", "TASK_STOP_DESC", stop),
    ]
    for name, delimiter, body in descriptions:
        if not body or "`" in body and delimiter == "TASK_DESC":
            pass
        if ")" + delimiter + '"' in body:
            sys.exit("description of %s contains the raw literal delimiter" % name)

    out = ['#include "agent-modules/subagent/task_tool.h"', "",
           "// Generated from packages/agent-tools/src/desktop/builtin-defs.ts and",
           "// packages/shared/src/subagent-roles.ts; do not edit by hand. scripts/",
           "// gen_subagent_task_description.py regenerates it and fails if an",
           "// interpolation is left unexpanded.", "",
           "namespace mcode::agent_modules::subagent {", ""]
    for name, delimiter, body in descriptions:
        out.append('const char* %s() { return R"%s(%s)%s"; }' % (name, delimiter, body, delimiter))
        out.append("")
    out.append("}  // namespace mcode::agent_modules::subagent")
    out.append("")
    with open(OUT, "w", encoding="utf-8") as handle:
        handle.write("\n".join(out))
    print("wrote %s (%s)" % (OUT, ", ".join("%s %d" % (n, len(b)) for n, _, b in descriptions)))


if __name__ == "__main__":
    main()
