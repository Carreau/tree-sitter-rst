"""Nesting deeper than the scanner's indentation stack is an ERROR.

The scanner used to emit the same zero-width indent forever once the stack was
full, taking all the memory. The parse runs in a subprocess with limited memory,
so a regression fails the test instead of taking the machine down.
"""

from __future__ import annotations

import subprocess
import sys

import pytest

SCRIPT = """
import resource, sys
import tree_sitter, tree_sitter_rst

limit = 1024**3
resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
language = tree_sitter.Language(tree_sitter_rst.language())
source = sys.stdin.buffer.read()
tree = tree_sitter.Parser(language).parse(source)
print(tree.root_node.has_error)
"""

MAX_DEPTH = 99  # RST_SCANNER_STACK_MAX_CAPACITY

NESTED = {
    "bullet lists": lambda depth: "- " * depth + "x\n",
    "field lists": lambda depth: "".join(" " * i + ":a:\n" for i in range(depth)),
    "block quotes": lambda depth: "".join(" " * i + "x\n\n" for i in range(depth + 1)),
    "definitions": lambda depth: "".join(" " * i + "x\n" for i in range(depth + 1)),
}


def has_error(source: str) -> bool:
    result = subprocess.run(
        [sys.executable, "-c", SCRIPT],
        input=source.encode(),
        capture_output=True,
        check=True,
        timeout=60,
    )
    return result.stdout.strip() == b"True"


@pytest.mark.skipif(sys.platform != "linux", reason="needs RLIMIT_AS")
@pytest.mark.parametrize("construct", NESTED)
def test_nesting_limit(construct: str) -> None:
    nested = NESTED[construct]
    assert not has_error(nested(MAX_DEPTH))
    assert has_error(nested(MAX_DEPTH + 1))
    assert has_error(nested(1000))


@pytest.mark.skipif(sys.platform != "linux", reason="needs RLIMIT_AS")
def test_text_indented_below_the_limit_terminates() -> None:
    lists = "- " * 98 + "x\n\n" + " " * 200 + "y\n\n" + " " * 201 + "z\n"
    assert has_error(lists)
