#!/usr/bin/env python3

# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations
# under the License.

"""
Prints the arguments in a GCC/Clang response file (@file), each followed by a NUL byte.  The
compiler wrapper uses this to see the arguments Meson passes in response files.
"""

import sys

from typing import List, Optional


def parse_response_file(text: str) -> List[str]:
    """
    Splits the way libiberty's buildargv() does: a backslash escapes the next character, even
    inside quotes.

    >>> parse_response_file("-o 'a b' c\\\\\\\\d \\"e'f\\" ''\\n-lm")
    ['-o', 'a b', 'c\\\\d', "e'f", '', '-lm']
    """
    args: List[str] = []
    current: Optional[str] = None
    quote: Optional[str] = None
    i = 0
    while i < len(text):
        c = text[i]
        if c == '\\' and i + 1 < len(text):
            current = (current or '') + text[i + 1]
            i += 2
            continue
        if quote:
            if c == quote:
                quote = None
            else:
                current = (current or '') + c
        elif c.isspace():
            if current is not None:
                args.append(current)
                current = None
        elif c in ('"', "'"):
            quote = c
            current = current or ''
        else:
            current = (current or '') + c
        i += 1
    if current is not None:
        args.append(current)
    return args


def main() -> None:
    with open(sys.argv[1]) as response_file:
        args = parse_response_file(response_file.read())
    sys.stdout.write(''.join(arg + '\0' for arg in args))


if __name__ == '__main__':
    main()
