#!/usr/bin/env python3
"""Converts automerge-perf's edit-by-index/editing-trace.js into trace.json
for bench/trace.{h,cpp} to load. See plans/phase-2-crdt.md, Stage D.

editing-trace.js is a CommonJS module:

    const edits = [
      [0, 0, "\\"],
      [59, 1],
      ...
    ];
    const finalText = "...";
    if (typeof module === 'object') module.exports = { edits, finalText }

Each edit is `[pos, delCount]` (delete-only) or `[pos, delCount, char]`
(insert-only in this dataset -- delCount is always 0 on insert entries and
the inserted text is always exactly one character; see baseline.js's
`chars.splice(...edit)`, i.e. JS Array.splice(start, deleteCount, ...items)
semantics). The only string escapes present in the dataset are \\, \n, \" --
all valid Python string escapes too, so each edit line (and the finalText
literal) is parseable directly with ast.literal_eval without needing a real
JS parser.

Output schema (trace.json), a genuine, valid JSON document:
    {
      "finalText": "...",
      "edits": [[pos, del, "ins-or-empty"], ...]   // every edit normalized
                                                     // to 3 elements, ins=""
                                                     // for delete-only.
    }
"""

import ast
import json
import sys


def main() -> None:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <editing-trace.js> <trace.json>", file=sys.stderr)
        sys.exit(2)
    src_path, dst_path = sys.argv[1], sys.argv[2]

    with open(src_path, "r", encoding="utf-8") as f:
        content = f.read()

    edits_marker = "const edits = "
    final_text_marker = "\nconst finalText = "

    edits_start = content.index(edits_marker) + len(edits_marker)
    edits_end = content.index(final_text_marker)
    edits_src = content[edits_start:edits_end].strip()
    if edits_src.endswith(";"):
        edits_src = edits_src[:-1].strip()
    edits = ast.literal_eval(edits_src)

    ft_start = edits_end + len(final_text_marker)
    ft_end = content.index("\n", ft_start)
    ft_src = content[ft_start:ft_end].strip()
    if ft_src.endswith(";"):
        ft_src = ft_src[:-1].strip()
    final_text = ast.literal_eval(ft_src)

    insert_count = sum(1 for e in edits if len(e) > 2)
    delete_count = sum(1 for e in edits if len(e) == 2)
    assert insert_count + delete_count == len(edits), "unexpected edit tuple shape in trace"

    normalized = [[e[0], e[1], (e[2] if len(e) > 2 else "")] for e in edits]

    with open(dst_path, "w", encoding="utf-8") as f:
        json.dump({"finalText": final_text, "edits": normalized}, f)

    print(
        f"{len(edits)} edits ({insert_count} inserts, {delete_count} deletes), "
        f"final text {len(final_text)} chars -> {dst_path}",
        file=sys.stderr,
    )


if __name__ == "__main__":
    main()
