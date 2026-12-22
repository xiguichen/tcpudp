#!/usr/bin/env python3
"""Generate a random encryption key for tcpudp.

Prints a 256-bit key as a 64-character hexadecimal string to stdout.
"""

import secrets
import sys


def generate_encryption_key() -> str:
    return secrets.token_hex(32)


def main() -> int:
    print(generate_encryption_key())
    return 0


if __name__ == "__main__":
    sys.exit(main())
