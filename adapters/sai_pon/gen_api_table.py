#!/usr/bin/env python3
# Lists the members of sai_pon_api_t as PON_API_MEMBER(name) lines, so the
# method table covers exactly the header it is built against.
#
# SPDX-License-Identifier: Apache-2.0
import re
import sys

header, out = sys.argv[1], sys.argv[2]
text = open(header, encoding="utf-8").read()
body = re.search(r"typedef struct _sai_pon_api_t\s*\{(.*?)\}\s*sai_pon_api_t;", text, re.S)
if not body:
    sys.exit(f"{header}: no sai_pon_api_t")
members = re.findall(r"^\s*sai_\w+_fn\s+(\w+);", body.group(1), re.M)
if not members:
    sys.exit(f"{header}: sai_pon_api_t has no members")
with open(out, "w", encoding="utf-8") as f:
    f.write(f"// Generated from {header.rsplit('/', 1)[-1]}; do not edit.\n")
    f.write(f"#define PON_API_MEMBER_COUNT {len(members)}\n")
    for m in members:
        f.write(f"PON_API_MEMBER({m})\n")
