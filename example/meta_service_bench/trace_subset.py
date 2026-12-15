#!/usr/bin/env python3
# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Write the first few model requests of each replay session as JSONL."""

import argparse
import json
from itertools import islice
from operator import itemgetter


def model_requests(entries):
    """Flatten subagent groups in the same order as the replay reader."""
    for entry in entries:
        if "requests" in entry:
            yield from model_requests(entry["requests"])
        else:
            yield entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", help="Input JSONL file")
    parser.add_argument("--sessions", type=int, help="Keep the first N sessions (default: all)")
    parser.add_argument("--rounds", type=int, default=3, help="Model requests per session in replay order (default: 3)")
    args = parser.parse_args()
    if args.rounds < 1 or (args.sessions is not None and args.sessions < 1):
        parser.error("--sessions and --rounds must be positive")

    with open(args.source, encoding="utf-8") as source:
        for line in islice(source, args.sessions):
            trace = json.loads(line)
            requests = sorted(model_requests(trace["requests"]), key=itemgetter("t"))
            trace["requests"] = requests[:args.rounds]
            print(json.dumps(trace, separators=(",", ":")))


if __name__ == "__main__":
    main()
