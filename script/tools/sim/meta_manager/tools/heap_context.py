# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
# Licensed under Mulan PSL v2. See the repository LICENSE file.

import argparse
import signal
import sys
from pathlib import Path

""" ----------------------------------------------------------------------- """


def _print_context(row: str, margin: int) -> None:
    print(row)

    _, _, location = row.split(maxsplit=2)
    filepath, _, line = location.rpartition(":")

    target = int(line)
    lines = Path(filepath).read_text(encoding="utf-8").splitlines()

    for i, line in enumerate(lines, start=1):
        if target - margin <= i <= target + margin:
            marker = ">" if i == target else " "
            print(f"  {marker} {i:5} | {line}")

    print()  # newline


""" ----------------------------------------------------------------------- """


def main() -> None:
    # Exit without a traceback when a pipe consumer stops reading
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)

    parser = argparse.ArgumentParser()
    parser.add_argument("--margin", type=int, default=3)
    args = parser.parse_args()

    for row in sys.stdin:
        _print_context(row.rstrip("\n"), args.margin)


if __name__ == "__main__":
    main()
